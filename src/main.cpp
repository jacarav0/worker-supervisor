#include <unistd.h>
#include <sys/wait.h>
#include <fstream>
#include <sstream>
#include <iostream>
#include <map>
#include <string>
#include <vector>
#include <chrono>
#include <algorithm>
#include <csignal>
volatile sig_atomic_t stop_requested = 0;
void on_signal(int) { stop_requested = 1; }
using Clock = std::chrono::steady_clock;


struct Worker {
    std::string name;
    std::vector<std::string> args;
    pid_t pid = -1;
    int delay = 1;
    Clock::time_point started, restart_at;
};

std::vector<Worker> load(const std::string& path) {
    std::vector<Worker> ws;
    std::ifstream f(path);
    std::string line;
    while (std::getline(f, line)) {
        if (line.empty() || line[0] == '#') continue;
        std::istringstream ss(line);
        Worker w; ss >> w.name;
        for (std::string a; ss >> a;) w.args.push_back(a);
        if (!w.args.empty()) ws.push_back(w);
    }
    return ws;
}

void spawn(Worker& w) {
    std::vector<char*> argv;
    for (auto& a : w.args) argv.push_back(a.data());
    argv.push_back(nullptr);
    pid_t pid = fork();
    if (pid == 0) { execvp(argv[0], argv.data()); perror("execvp"); _exit(127); }
    w.pid = pid;
    w.started = Clock::now();
    std::cout << "[" << w.name << "] started pid=" << pid << std::endl;
};


int main(int argc, char** argv) {
    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);
    auto workers = load(argc > 1 ? argv[1] : "workers.conf");
    std::map<pid_t, Worker*> by_pid;
    for (auto& w : workers) { spawn(w); by_pid[w.pid] = &w; }

    while (true) {
        int status;
        pid_t pid = waitpid(-1, &status, WNOHANG);   // don't block
        if (pid > 0 && by_pid.count(pid)) {
            Worker* w = by_pid[pid]; by_pid.erase(pid);
            auto ran = std::chrono::duration_cast<std::chrono::seconds>(Clock::now() - w->started).count();
            if (ran >= 10) w->delay = 1;
            std::cout << "[" << w->name << "] died after " << ran << "s, restart in " << w->delay << "s" << std::endl;
            w->restart_at = Clock::now() + std::chrono::seconds(w->delay);
            w->delay = std::min(w->delay * 2, 30);
            w->pid = -1;
        }
        for (auto& w : workers)
            if (w.pid == -1 && Clock::now() >= w.restart_at) { spawn(w); by_pid[w.pid] = &w; }
        usleep(50 * 1000);   // 50ms tick
    }
}