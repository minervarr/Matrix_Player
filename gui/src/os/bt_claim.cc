#include "os/bt_claim.hh"

#include <errno.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <thread>

namespace btclaim {

namespace {

const char* kMarkerLine = "# managed by Matrix Player";

// Runs argv without a shell. Returns the exit status, or -1 if it could not be
// run or did not finish inside timeoutMs (then it is killed).
int runBounded(const char* const* argv, int timeoutMs) {
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        // Silence the child: systemctl's chatter must not land in our log.
        FILE* nul = fopen("/dev/null", "w");
        if (nul) { dup2(fileno(nul), 1); dup2(fileno(nul), 2); }
        execvp(argv[0], const_cast<char* const*>(argv));
        _exit(127);
    }
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(timeoutMs);
    for (;;) {
        int st = 0;
        pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == pid) return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
        if (r < 0 && errno != EINTR) return -1;
        if (std::chrono::steady_clock::now() >= deadline) {
            kill(pid, SIGKILL);
            waitpid(pid, nullptr, 0);
            return -1;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
}

bool restartServer(std::string& err) {
    const char* const argv[] = {"systemctl", "--user", "restart", "wireplumber", nullptr};
    int rc = runBounded(argv, 8000);
    if (rc == 0) {
        // WirePlumber is up when systemctl returns, but its BlueZ monitor
        // needs a moment to register (or not register) its endpoints.
        std::this_thread::sleep_for(std::chrono::milliseconds(1200));
        return true;
    }
    err = rc == 127
        ? "systemctl was not found. Run: systemctl --user restart wireplumber"
        : "Could not restart WirePlumber (systemctl --user restart wireplumber).";
    return false;
}

bool mkdirs(const std::string& dir) {
    std::string cur;
    std::istringstream ss(dir);
    std::string part;
    if (!dir.empty() && dir[0] == '/') cur = "/";
    while (std::getline(ss, part, '/')) {
        if (part.empty()) continue;
        cur += part;
        if (mkdir(cur.c_str(), 0755) != 0 && errno != EEXIST) return false;
        cur += "/";
    }
    return true;
}

}  // namespace

std::string dropinFileName() { return "matrix-player-bt-release.conf"; }

std::string dropinDir(const std::string& home, const std::string& xdgConfig) {
    std::string base = !xdgConfig.empty() ? xdgConfig : home + "/.config";
    return base + "/wireplumber/wireplumber.conf.d";
}

std::string dropinContents() {
    return std::string(kMarkerLine) + "\n"
        "# Written by Matrix Player when Bluetooth output is applied, removed when\n"
        "# it closes or another output is applied. Editing it by hand is harmless;\n"
        "# the player rewrites it.\n"
        "#\n"
        "# WHY: PipeWire registers an A2DP *source* endpoint for the whole adapter,\n"
        "# and BlueZ gives the stream to it before Matrix Player's own endpoint.\n"
        "# Dropping a2dp_source stops that.\n"
        "#\n"
        "# hfp_ag is KEPT on purpose: measured on a real speaker, host-initiated\n"
        "# connects fail (br-connection-create-socket) without it. Handsfree would\n"
        "# then be offered as a profile, and switching to it tears A2DP down and\n"
        "# stops the music, so the rule below disables every Bluetooth card in\n"
        "# WirePlumber: no card, no profile to switch to. The profiles stay\n"
        "# registered with BlueZ; only PipeWire's use of them is off.\n"
        "# COST: no other app can use Bluetooth output or its microphone through\n"
        "# PipeWire while this file exists.\n"
        "\n"
        "monitor.bluez.properties = {\n"
        "  bluez5.roles = [ a2dp_sink hfp_ag ]\n"
        "}\n"
        "\n"
        "monitor.bluez.rules = [\n"
        "  {\n"
        "    matches = [ { device.name = \"~bluez_card.*\" } ]\n"
        "    actions = { update-props = { device.disabled = true } }\n"
        "  }\n"
        "]\n";
}

bool isCurrentContents(const std::string& text) { return text == dropinContents(); }

bool isManagedContents(const std::string& text) {
    // First line, not "somewhere": a user's hand-written copy may quote it.
    return text.compare(0, std::string(kMarkerLine).size(), kMarkerLine) == 0;
}

std::string dropinPath() {
    const char* h = getenv("HOME");
    const char* x = getenv("XDG_CONFIG_HOME");
    return dropinDir(h ? h : "", x ? x : "") + "/" + dropinFileName();
}

namespace {
bool readDropin(std::string& out) {
    std::ifstream f(dropinPath());
    if (!f) return false;
    std::stringstream ss;
    ss << f.rdbuf();
    out = ss.str();
    return true;
}
}  // namespace

bool held() {
    std::string t;
    return readDropin(t) && isManagedContents(t);
}

bool serverRunning() {
    const char* const argv[] = {"systemctl", "--user", "is-active", "--quiet",
                                "wireplumber", nullptr};
    return runBounded(argv, 3000) == 0;
}

bool claim(std::string& err) {
    err.clear();
    // An older version of our own file is rewritten (its roles differ); a
    // current one is a no-op, so a repeat Apply does not restart the server.
    std::string existing;
    if (readDropin(existing) && isManagedContents(existing) && isCurrentContents(existing))
        return true;
    if (!serverRunning()) return true;   // nothing registers the endpoint
    const std::string path = dropinPath();
    const std::string dir = path.substr(0, path.rfind('/'));
    if (!mkdirs(dir)) { err = "Could not create " + dir; return false; }
    {
        // A hand-made copy of the same name is adopted: same purpose, now ours.
        std::ofstream f(path, std::ios::trunc);
        if (!f) { err = "Could not write " + path; return false; }
        f << dropinContents();
        if (!f) { err = "Could not write " + path; return false; }
    }
    if (!restartServer(err)) {
        remove(path.c_str());     // do not leave a claim we could not apply
        return false;
    }
    return true;
}

bool release(std::string& err) {
    err.clear();
    if (!held()) return true;
    const std::string path = dropinPath();
    if (remove(path.c_str()) != 0 && errno != ENOENT) {
        err = "Could not remove " + path;
        return false;
    }
    if (!serverRunning()) return true;
    return restartServer(err);
}

}  // namespace btclaim
