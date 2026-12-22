#include <unistd.h>
#include <sys/wait.h>
#include <sys/syscall.h>
#include <sys/signalfd.h>
#include <poll.h>
#include <fstream>
#include <sstream>
#include <iostream>
#include <map>
#include <string>
#include <vector>
#include <chrono>
#include <algorithm>
#include <csignal>
#include <iterator>
#include <sqlite3.h>
#include "toml.hpp"

sqlite3* db = nullptr;
using Clock = std::chrono::steady_clock;

struct Worker {
    std::string name;
    std::string command, cwd;
    std::map<std::string, std::string> env;
    pid_t pid = -1;   // -1 means "waiting to restart"
    int delay = 1;
    int pidfd = -1;   // -1 means "no pidfd open"
    Clock::time_point started, restart_at;
};

// how long poll() may sleep before the next restart is due
int next_timeout_ms(const std::vector<Worker>& workers, Clock::time_point now) {
    int best = -1;  // -1 = nothing scheduled
    for (const auto& w : workers) {
        if (w.pid != -1) continue;  // running, no restart due
        auto left = std::chrono::ceil<std::chrono::milliseconds>(w.restart_at - now).count();
        int ms = static_cast<int>(std::max<long long>(left, 0));
        if (best == -1 || ms < best) best = ms;
    }
    return best;
}

std::vector<Worker> load(const std::string& path) {
    std::vector<Worker> ws;
    toml::table cfg;
    try { cfg = toml::parse_file(path); }
    catch (const toml::parse_error& e) { std::cerr << "config error: " << e << "\n"; return ws; }
    if (auto arr = cfg["worker"].as_array())
        for (auto& node : *arr) {
            auto* t = node.as_table();
            if (!t) continue;
            Worker w;
            w.name    = (*t)["name"].value_or(std::string{});
            w.command = (*t)["command"].value_or(std::string{});
            w.cwd     = (*t)["cwd"].value_or(std::string{"."});
            if (auto env = (*t)["env"].as_table())
                for (auto& [k, v] : *env)
                    w.env[std::string(k.str())] = v.value_or(std::string{});
            if (!w.name.empty() && !w.command.empty()) ws.push_back(w);
        }
    return ws;
}

// when the kernel says this process started (0 = no such process)
long long proc_start_time(pid_t pid) {
    std::ifstream f("/proc/" + std::to_string(pid) + "/stat");
    std::string s((std::istreambuf_iterator<char>(f)), {});
    auto pos = s.rfind(')');  // the name in (...) can contain spaces, so skip past it
    if (pos == std::string::npos) return 0;
    std::istringstream in(s.substr(pos + 1));
    std::string skip;
    for (int i = 0; i < 19; i++) in >> skip;  // fields 3 to 21
    long long start = 0;
    in >> start;                              // field 22: starttime
    return start;
}

void db_open() {
    sqlite3_open("state.db", &db);
    sqlite3_exec(db, "CREATE TABLE IF NOT EXISTS workers("
                     "name TEXT PRIMARY KEY, pid INTEGER, restarts INTEGER DEFAULT 0)",
                 nullptr, nullptr, nullptr);
    // adds the column once; on later runs this fails harmlessly
    sqlite3_exec(db, "ALTER TABLE workers ADD COLUMN start_time INTEGER DEFAULT 0",
                 nullptr, nullptr, nullptr);
}

void db_save(const Worker& w) {
    sqlite3_stmt* st;
    sqlite3_prepare_v2(db,
        "INSERT INTO workers(name,pid,start_time) VALUES(?,?,?) "
        "ON CONFLICT(name) DO UPDATE SET pid=excluded.pid, "
        "start_time=excluded.start_time, restarts=restarts+1",
        -1, &st, nullptr);
    sqlite3_bind_text(st, 1, w.name.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(st, 2, w.pid);
    sqlite3_bind_int64(st, 3, proc_start_time(w.pid));
    sqlite3_step(st);
    sqlite3_finalize(st);
}

void spawn(Worker& w) {
    pid_t pid = fork();
    if (pid == 0) {
        setpgid(0, 0);
        sigset_t none;
        sigemptyset(&none);
        sigprocmask(SIG_SETMASK, &none, nullptr);  // let the worker receive signals
        if (chdir(w.cwd.c_str()) != 0) { perror("chdir"); _exit(127); }
        for (auto& [k, v] : w.env) setenv(k.c_str(), v.c_str(), 1);
        std::string cmd = "exec " + w.command;
        execl("/bin/sh", "sh", "-c", cmd.c_str(), (char*)nullptr);
        perror("execl"); _exit(127);
    }
    setpgid(pid, pid);   // parent too, so there's no race
    w.pid = pid;
    w.pidfd = syscall(SYS_pidfd_open, pid, 0);   // parent only, new pid
    if (w.pidfd < 0) perror("pidfd_open");
    w.started = Clock::now();
    db_save(w);
    std::cout << "[" << w.name << "] started pid=" << pid << std::endl;
}

// take back workers that outlived a crashed supervisor
void adopt_survivors(std::vector<Worker>& workers) {
    sqlite3_stmt* st;
    sqlite3_prepare_v2(db, "SELECT name, pid, start_time FROM workers", -1, &st, nullptr);
    while (sqlite3_step(st) == SQLITE_ROW) {
        std::string name = (const char*)sqlite3_column_text(st, 0);
        pid_t pid = sqlite3_column_int(st, 1);
        long long saved_start = sqlite3_column_int64(st, 2);
        for (auto& w : workers) {
            if (w.name != name || pid <= 0 || saved_start == 0) continue;
            int fd = syscall(SYS_pidfd_open, pid, 0);
            if (fd < 0) continue;  // already gone
            // open first, then check, so the pid can't be reused in between
            if (proc_start_time(pid) != saved_start) { close(fd); continue; }
            w.pid = pid;
            w.pidfd = fd;
            w.started = Clock::now();
            std::cout << "[" << name << "] adopted pid=" << pid << std::endl;
        }
    }
    sqlite3_finalize(st);
}

int main(int argc, char** argv) {
    db_open();

    // turn SIGINT/SIGTERM into an fd that poll() can watch
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGTERM);
    sigprocmask(SIG_BLOCK, &mask, nullptr);
    int sigfd = signalfd(-1, &mask, SFD_CLOEXEC);
    if (sigfd < 0) { perror("signalfd"); return 1; }

    auto workers = load(argc > 1 ? argv[1] : "workers.toml");
    if (workers.empty()) {
        std::cerr << "error: no workers loaded (missing or empty config?)\n";
        return 1;
    }

    adopt_survivors(workers);
    std::map<pid_t, Worker*> by_pid;
    for (auto& w : workers) {
        if (w.pid == -1) spawn(w);  // only start what isn't already running
        by_pid[w.pid] = &w;
    }

    while (true) {
        // 1. collect every live pidfd
        std::vector<pollfd> fds;
        std::vector<Worker*> owners;
        for (auto& wk : workers) {
            if (wk.pidfd >= 0) {
                fds.push_back({wk.pidfd, POLLIN, 0});
                owners.push_back(&wk);
            }
        }
        fds.push_back({sigfd, POLLIN, 0});  // always last, has no owner

        // 2. sleep until a worker dies, a restart is due, or a stop signal arrives
        poll(fds.data(), fds.size(), next_timeout_ms(workers, Clock::now()));
        if (fds.back().revents & POLLIN) break;  // Ctrl+C or SIGTERM

        // 3. reap only the ones that died
        for (size_t i = 0; i < owners.size(); i++) {
            if (!(fds[i].revents & POLLIN)) continue;
            int status;
            pid_t pid = owners[i]->pid;
            waitpid(pid, &status, 0);  // fails for adopted workers, which is fine

            if (by_pid.count(pid)) {
                Worker* w = by_pid[pid]; by_pid.erase(pid);
                close(w->pidfd);
                w->pidfd = -1;
                auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::system_clock::now().time_since_epoch()).count();
                std::cout << "REAP " << pid << " " << ns << std::endl;
                kill(-pid, SIGKILL);
                auto ran = std::chrono::duration_cast<std::chrono::seconds>(Clock::now() - w->started).count();
                if (ran >= 10) w->delay = 1;
                std::cout << "[" << w->name << "] died after " << ran << "s, restart in " << w->delay << "s" << std::endl;
                w->restart_at = Clock::now() + std::chrono::seconds(w->delay);
                w->delay = std::min(w->delay * 2, 30);
                w->pid = -1;
            }
        }

        // 4. restart anyone whose backoff is over
        for (auto& w : workers)
            if (w.pid == -1 && Clock::now() >= w.restart_at) { spawn(w); by_pid[w.pid] = &w; }
    }

    std::cout << "shutting down\n";
    for (auto& w : workers) if (w.pid > 0) kill(-w.pid, SIGTERM);

    // wait up to 5s, using pidfds because waitpid can't see adopted workers
    auto deadline = Clock::now() + std::chrono::seconds(5);
    bool all_dead = false;
    while (!all_dead && Clock::now() < deadline) {
        all_dead = true;
        for (auto& w : workers) {
            if (w.pid <= 0) continue;
            pollfd p{w.pidfd, POLLIN, 0};
            if (poll(&p, 1, 0) == 0) all_dead = false;  // still running
        }
        if (!all_dead) usleep(50000);
    }

    for (auto& w : workers) if (w.pid > 0) kill(-w.pid, SIGKILL);
    while (waitpid(-1, nullptr, 0) > 0) {}
    close(sigfd);
    sqlite3_close(db);
    std::cout << "all workers stopped\n";
    return 0;
}