#include "os/pipewire_codec.hh"

#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>

namespace pwcodec {

namespace {

// Runs argv (no shell), returns its stdout; false if it cannot start, times out or exits non-zero.
bool run(const std::vector<std::string>& args, std::string& out) {
    int fd[2];
    if (pipe(fd) != 0) return false;
    pid_t pid = fork();
    if (pid < 0) { close(fd[0]); close(fd[1]); return false; }
    if (pid == 0) {
        dup2(fd[1], STDOUT_FILENO);
        close(fd[0]); close(fd[1]);
        std::vector<char*> argv;
        for (const std::string& a : args) argv.push_back(const_cast<char*>(a.c_str()));
        argv.push_back(nullptr);
        execvp(argv[0], argv.data());
        _exit(127);
    }
    close(fd[1]);
    out.clear();
    char buf[1024];
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(4);
    ssize_t n;
    while (std::chrono::steady_clock::now() < until && (n = read(fd[0], buf, sizeof buf)) > 0)
        out.append(buf, static_cast<size_t>(n));
    close(fd[0]);
    int status = 0;
    waitpid(pid, &status, 0);
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

}  // namespace

Result selectBest(const std::string& mac) {
    Result r;
    const std::string card = cardNameFromMac(mac);
    if (card.empty()) { r.message = "Not a Bluetooth address."; return r; }
    const std::string object = "/card/" + card + "/bluez5";

    std::string listing;
    if (!run({"pactl", "send-message", object, "list-codecs"}, listing)) {
        r.message = "The sound server did not list this headphone's codecs.";
        return r;
    }
    const std::vector<Entry> list = parseCodecList(listing);
    const Entry* best = pickBest(list);
    if (!best) { r.message = "No known codec was offered; nothing was changed."; return r; }

    std::string ignored;
    if (!run({"pactl", "send-message", object, "switch-codec", "\"" + best->name + "\""}, ignored)) {
        r.message = "The sound server refused to switch to " + best->description + ".";
        return r;
    }
    std::string now;
    if (!run({"pactl", "send-message", object, "get-codec"}, now) || parseCurrent(now) != best->name) {
        r.message = "Asked for " + best->description + " but it was not confirmed.";
        return r;
    }
    r.ok = true;
    r.codec = best->description;
    r.message = "Codec set to " + best->description + " (confirmed by the sound server).";
    return r;
}

}  // namespace pwcodec
