#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/syscall.h>
#include <sys/signalfd.h>
#include <poll.h>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <iostream>
#include <map>
#include <string>
#include <vector>
#include <chrono>
#include <algorithm>
#include <csignal>
#include <cstdio>
#include <iterator>
#include <sqlite3.h>
#include "toml.hpp"
#include "httplib.h"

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

    std::string memory_max;         // like "200M", empty = no limit
    std::string cgroup;             // group for new processes
    std::string live_cgroup;        // group the current process is in
    long long oom_seen = 0;         // out-of-memory kills already reported

    std::string log_file;
    int log_max_mb = 10;            // cap per log file, 0 = no cap

    int heartbeat_timeout = 0;      // seconds, 0 = off
    bool froze = false;             // we killed it for being silent
    std::string heartbeat_file;
    long long heartbeat_mtime = 0;  // last file timestamp we saw
    Clock::time_point last_beat;    // when we saw it change
};

// how long poll() may sleep before there's something to do
int next_timeout_ms(const std::vector<Worker>& workers, Clock::time_point now) {
    int best = -1;  // -1 = nothing scheduled
    for (const auto& w : workers) {
        int ms;
        if (w.pid == -1) {  // waiting to restart
            auto left = std::chrono::ceil<std::chrono::milliseconds>(w.restart_at - now).count();
            ms = static_cast<int>(std::max<long long>(left, 0));
        } else if (w.heartbeat_timeout > 0) {
            ms = 1000;      // check heartbeats once a second
        } else if (w.log_max_mb > 0) {
            ms = 5000;      // check log size every 5 seconds
        } else {
            continue;       // running, nothing to schedule
        }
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
            w.heartbeat_timeout = (*t)["heartbeat_timeout"].value_or(0);
            w.log_max_mb = (*t)["log_max_mb"].value_or(10);
            w.memory_max = (*t)["memory_max"].value_or(std::string{});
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

bool write_file(const std::string& path, const std::string& text) {
    std::ofstream f(path);
    f << text << std::flush;
    return f.good();
}

// the cgroup folder a process is in
std::string cgroup_of(pid_t pid) {
    std::ifstream f("/proc/" + std::to_string(pid) + "/cgroup");
    std::string line;
    while (std::getline(f, line))
        if (line.rfind("0::", 0) == 0) return "/sys/fs/cgroup" + line.substr(3);
    return "";
}

// how many processes the kernel killed here for going over the limit
long long oom_kills(const std::string& cgroup) {
    std::ifstream f(cgroup + "/memory.events");
    std::string key;
    long long n;
    while (f >> key >> n) if (key == "oom_kill") return n;
    return 0;
}

// make one cgroup per worker that has a memory limit
bool setup_cgroups(std::vector<Worker>& workers) {
    bool needed = false;
    for (auto& w : workers) if (!w.memory_max.empty()) needed = true;
    if (!needed) return true;

    // a cgroup can't hold processes and also limit its children,
    // so the supervisor moves into a group of its own first
    std::string root = cgroup_of(getpid());
    mkdir((root + "/supervisor").c_str(), 0755);
    if (!write_file(root + "/supervisor/cgroup.procs", std::to_string(getpid())) ||
        !write_file(root + "/cgroup.subtree_control", "+memory")) {
        std::cerr << "error: memory_max needs a cgroup we control. Start with:\n"
                     "  systemd-run --user --scope -p Delegate=yes ./build/supervisor\n";
        return false;
    }
    for (auto& w : workers) {
        if (w.memory_max.empty()) continue;
        w.cgroup = root + "/worker-" + w.name;
        mkdir(w.cgroup.c_str(), 0755);
        if (!write_file(w.cgroup + "/memory.max", w.memory_max)) {
            std::cerr << "error: [" << w.name << "] bad memory_max \"" << w.memory_max
                      << "\" (use something like 200M or 1G)\n";
            return false;
        }
        write_file(w.cgroup + "/memory.swap.max", "0");   // no dodging the limit with swap
        write_file(w.cgroup + "/memory.oom.group", "1");  // kill the whole worker, not one child
    }
    return true;
}

// when the file last changed, in nanoseconds (0 = no file yet)
long long file_mtime(const std::string& path) {
    struct stat s;
    if (stat(path.c_str(), &s) != 0) return 0;
    return s.st_mtim.tv_sec * 1000000000LL + s.st_mtim.tv_nsec;
}

// start counting silence from now
void reset_heartbeat(Worker& w) {
    w.heartbeat_mtime = file_mtime(w.heartbeat_file);
    w.last_beat = Clock::now();
}

// kill workers that are alive but have gone quiet
void check_heartbeats(std::vector<Worker>& workers) {
    for (auto& w : workers) {
        if (w.pid == -1 || w.heartbeat_timeout <= 0) continue;
        if (file_mtime(w.heartbeat_file) != w.heartbeat_mtime) {
            reset_heartbeat(w);  // it changed, so the worker is making progress
            continue;
        }
        if (Clock::now() - w.last_beat < std::chrono::seconds(w.heartbeat_timeout)) continue;
        std::cout << "[" << w.name << "] hung: no heartbeat for "
                  << w.heartbeat_timeout << "s, killing pid=" << w.pid << std::endl;
        w.froze = true;
        kill(-w.pid, SIGKILL);   // its pidfd wakes poll(), then it restarts as usual
        reset_heartbeat(w);      // so we don't report it twice
    }
}

// when a log gets too big, keep it as name.log.1 and start over
void check_logs(const std::vector<Worker>& workers) {
    for (auto& w : workers) {
        if (w.log_max_mb <= 0) continue;
        std::error_code ec;  // so a full disk can't crash the supervisor
        auto size = std::filesystem::file_size(w.log_file, ec);
        if (ec || size < w.log_max_mb * 1024ull * 1024ull) continue;
        std::filesystem::copy_file(w.log_file, w.log_file + ".1",
            std::filesystem::copy_options::overwrite_existing, ec);
        std::filesystem::resize_file(w.log_file, 0, ec);
        std::cout << "[" << w.name << "] log reached " << w.log_max_mb << " MB, rotated" << std::endl;
    }
}

void db_open() {
    sqlite3_open("state.db", &db);
    sqlite3_busy_timeout(db, 2000);  // wait if another process is using the file
    sqlite3_exec(db, "CREATE TABLE IF NOT EXISTS workers("
                     "name TEXT PRIMARY KEY, pid INTEGER, restarts INTEGER DEFAULT 0)",
                 nullptr, nullptr, nullptr);
    sqlite3_exec(db, "CREATE TABLE IF NOT EXISTS restarts(name TEXT, at INTEGER, reason TEXT);"
                     "CREATE INDEX IF NOT EXISTS restarts_by_name ON restarts(name, at);"
                     "CREATE TABLE IF NOT EXISTS supervisor("
                     "id INTEGER PRIMARY KEY, pid INTEGER, start_time INTEGER)",
                 nullptr, nullptr, nullptr);
    // adds the column once; on later runs this fails harmlessly
    sqlite3_exec(db, "ALTER TABLE workers ADD COLUMN start_time INTEGER DEFAULT 0",
                 nullptr, nullptr, nullptr);
}

// so "status" and the dashboard can tell if the supervisor is alive
void db_save_supervisor() {
    std::string sql = "INSERT OR REPLACE INTO supervisor(id,pid,start_time) VALUES(1," +
        std::to_string(getpid()) + "," + std::to_string(proc_start_time(getpid())) + ")";
    sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr);
}

// one row per death: who, when, why
void db_save_restart(const std::string& name, const std::string& reason) {
    sqlite3_stmt* st;
    sqlite3_prepare_v2(db, "INSERT INTO restarts(name,at,reason) VALUES(?,strftime('%s','now'),?)",
                       -1, &st, nullptr);
    sqlite3_bind_text(st, 1, name.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 2, reason.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_step(st);
    sqlite3_finalize(st);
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
    reset_heartbeat(w);
    w.live_cgroup = w.cgroup;
    if (!w.cgroup.empty()) w.oom_seen = oom_kills(w.cgroup);
    pid_t pid = fork();
    if (pid == 0) {
        setpgid(0, 0);
        if (!w.cgroup.empty()) {  // join before exec, so the limit covers everything
            int fd = open((w.cgroup + "/cgroup.procs").c_str(), O_WRONLY);
            if (fd < 0 || write(fd, "0", 1) != 1) { perror("cgroup"); _exit(127); }
            close(fd);
        }
        sigset_t none;
        sigemptyset(&none);
        sigprocmask(SIG_SETMASK, &none, nullptr);  // let the worker receive signals
        // the worker writes straight to its own file, so its logging
        // keeps working even if the supervisor crashes
        int log = open(w.log_file.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (log < 0) { perror("log file"); _exit(127); }
        dup2(log, STDOUT_FILENO);
        dup2(log, STDERR_FILENO);
        close(log);
        if (chdir(w.cwd.c_str()) != 0) { perror("chdir"); _exit(127); }
        for (auto& [k, v] : w.env) setenv(k.c_str(), v.c_str(), 1);
        if (w.heartbeat_timeout > 0) setenv("HEARTBEAT_FILE", w.heartbeat_file.c_str(), 1);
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
            reset_heartbeat(w);
            w.live_cgroup = cgroup_of(pid);  // still in the old supervisor's group
            w.oom_seen = oom_kills(w.live_cgroup);
            std::cout << "[" << name << "] adopted pid=" << pid << std::endl;
        }
    }
    sqlite3_finalize(st);
}

struct Status {
    std::string name, state;       // running, restarting or stopped
    int pid = 0, restarts = 0;
    long uptime = 0;               // seconds
    int restarts_24h = 0;
    std::string last_reason;       // empty = never restarted
    long long last_ago = 0;        // seconds since the last restart
};

// is the supervisor itself alive? same pid + start time check as for workers
bool supervisor_running() {
    bool alive = false;
    sqlite3_stmt* st;
    sqlite3_prepare_v2(db, "SELECT pid, start_time FROM supervisor", -1, &st, nullptr);
    if (sqlite3_step(st) == SQLITE_ROW) {
        long long start = sqlite3_column_int64(st, 1);
        alive = start > 0 && proc_start_time(sqlite3_column_int(st, 0)) == start;
    }
    sqlite3_finalize(st);
    return alive;
}

// what state.db and /proc say about each worker right now
std::vector<Status> read_status(const std::vector<Worker>& workers, bool supervisor) {
    std::vector<Status> out;
    double now = 0;  // seconds since boot
    std::ifstream("/proc/uptime") >> now;
    for (auto& w : workers) {
        Status s;
        s.name = w.name;
        long long start = 0;
        sqlite3_stmt* st;
        sqlite3_prepare_v2(db, "SELECT pid, start_time, restarts FROM workers WHERE name=?",
                           -1, &st, nullptr);
        sqlite3_bind_text(st, 1, w.name.c_str(), -1, SQLITE_TRANSIENT);
        if (sqlite3_step(st) == SQLITE_ROW) {
            s.pid = sqlite3_column_int(st, 0);
            start = sqlite3_column_int64(st, 1);
            s.restarts = sqlite3_column_int(st, 2);
        }
        sqlite3_finalize(st);

        // same pid and same start time = really our worker
        if (start > 0 && proc_start_time(s.pid) == start) {
            s.state = "running";
            s.uptime = static_cast<long>(now - double(start) / sysconf(_SC_CLK_TCK));
        } else {
            // dead: only a living supervisor will bring it back
            s.state = supervisor ? "restarting" : "stopped";
        }

        sqlite3_prepare_v2(db,
            "SELECT reason, strftime('%s','now') - at, "
            "(SELECT COUNT(*) FROM restarts WHERE name=?1 AND at > strftime('%s','now') - 86400) "
            "FROM restarts WHERE name=?1 ORDER BY at DESC, rowid DESC LIMIT 1", -1, &st, nullptr);
        sqlite3_bind_text(st, 1, w.name.c_str(), -1, SQLITE_TRANSIENT);
        if (sqlite3_step(st) == SQLITE_ROW) {
            s.last_reason = (const char*)sqlite3_column_text(st, 0);
            s.last_ago = sqlite3_column_int64(st, 1);
            s.restarts_24h = sqlite3_column_int(st, 2);
        }
        sqlite3_finalize(st);
        out.push_back(s);
    }
    return out;
}

// print one line per worker, from a second terminal
int show_status(const std::string& config) {
    auto workers = load(config);
    if (workers.empty()) { std::cerr << "error: no workers in " << config << "\n"; return 1; }
    db_open();
    printf("%-16s %-10s %8s %10s %9s\n", "NAME", "STATE", "PID", "UPTIME", "RESTARTS");
    for (auto& s : read_status(workers, supervisor_running())) {
        if (s.state == "running")
            printf("%-16s %-10s %8d %9lds %9d\n", s.name.c_str(), "running", s.pid, s.uptime, s.restarts);
        else
            printf("%-16s %-10s %8s %10s %9d\n", s.name.c_str(), s.state.c_str(), "-", "-", s.restarts);
    }
    sqlite3_close(db);
    return 0;
}

// the last part of a file, starting at a full line
std::string read_tail(const std::string& path, long long max_bytes) {
    std::ifstream f(path, std::ios::binary | std::ios::ate);  // ate = open at the end
    if (!f) return "";
    long long size = f.tellg();
    long long start = std::max(0LL, size - max_bytes);
    f.seekg(start);
    std::string text((std::istreambuf_iterator<char>(f)), {});
    if (start > 0) text.erase(0, text.find('\n') + 1);  // drop the line we cut in half
    return text;
}

// a small web server: "/" is the page, "/api/workers" is the data it shows
int run_dashboard(const std::string& config) {
    auto workers = load(config);
    if (workers.empty()) { std::cerr << "error: no workers in " << config << "\n"; return 1; }
    db_open();
    char machine[256] = "";
    gethostname(machine, sizeof(machine) - 1);

    httplib::Server server;

    // refuse requests that reached us through some other website's name
    server.set_pre_routing_handler([](const httplib::Request& req, httplib::Response& res) {
        auto host = req.get_header_value("Host");
        if (host == "localhost:8080" || host == "127.0.0.1:8080")
            return httplib::Server::HandlerResponse::Unhandled;  // fine, carry on
        res.status = 403;
        return httplib::Server::HandlerResponse::Handled;
    });

    // read the file on every request, so you can edit the page and just refresh
    server.Get("/", [](const httplib::Request&, httplib::Response& res) {
        std::ifstream f("web/index.html");
        if (!f) {
            res.status = 500;
            res.set_content("web/index.html not found. Start this from the project folder.", "text/plain");
            return;
        }
        res.set_content(std::string((std::istreambuf_iterator<char>(f)), {}), "text/html");
    });

    server.Get("/api/workers", [&](const httplib::Request&, httplib::Response& res) {
        bool supervisor = supervisor_running();
        toml::array list;
        for (auto& s : read_status(workers, supervisor))
            list.push_back(toml::table{
                {"name", s.name},
                {"state", s.state},
                {"pid", s.state == "running" ? s.pid : 0},
                {"uptime", static_cast<int64_t>(s.uptime)},
                {"restarts", s.restarts},
                {"restarts_24h", s.restarts_24h},
                {"last_reason", s.last_reason},
                {"last_ago", static_cast<int64_t>(s.last_ago)}});
        std::ostringstream json;
        json << toml::json_formatter{toml::table{
            {"machine", std::string(machine)}, {"supervisor", supervisor}, {"workers", list}}};
        res.set_content(json.str(), "application/json");
    });

    server.Get("/api/log", [&](const httplib::Request& req, httplib::Response& res) {
        auto name = req.get_param_value("name");
        for (auto& w : workers) {
            if (w.name != name) continue;  // only names from the config, never a path
            res.set_content(read_tail("logs/" + w.name + ".log", 32 * 1024), "text/plain; charset=utf-8");
            return;
        }
        res.status = 404;
    });

    std::cout << "dashboard on http://localhost:8080 (Ctrl+C to stop)" << std::endl;
    // 127.0.0.1 = only this machine can connect
    if (!server.listen("127.0.0.1", 8080)) {
        std::cerr << "error: could not use port 8080 (already in use?)\n";
        return 1;
    }
    return 0;
}

int main(int argc, char** argv) {
    if (argc > 1 && std::string(argv[1]) == "status")
        return show_status(argc > 2 ? argv[2] : "workers.toml");

    if (argc > 1 && std::string(argv[1]) == "dashboard")
        return run_dashboard(argc > 2 ? argv[2] : "workers.toml");

    if (argc > 2 && std::string(argv[1]) == "logs") {
        std::string file = "logs/" + std::string(argv[2]) + ".log";
        execlp("tail", "tail", "-n", "50", "-F", file.c_str(), (char*)nullptr);
        perror("tail"); return 1;
    }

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

    if (!setup_cgroups(workers)) return 1;
    db_save_supervisor();

    // full path, because each worker may run in a different folder
    auto hb_dir = std::filesystem::current_path() / "heartbeats";
    std::filesystem::create_directories(hb_dir);
    for (auto& w : workers) w.heartbeat_file = (hb_dir / w.name).string();

    auto log_dir = std::filesystem::current_path() / "logs";
    std::filesystem::create_directories(log_dir);
    for (auto& w : workers) w.log_file = (log_dir / (w.name + ".log")).string();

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

        // 2. sleep until a worker dies, something is due, or a stop signal arrives
        poll(fds.data(), fds.size(), next_timeout_ms(workers, Clock::now()));
        if (fds.back().revents & POLLIN) break;  // Ctrl+C or SIGTERM

        // 3. reap only the ones that died
        for (size_t i = 0; i < owners.size(); i++) {
            if (!(fds[i].revents & POLLIN)) continue;
            int status = 0;
            pid_t pid = owners[i]->pid;
            bool ours = waitpid(pid, &status, 0) == pid;  // fails for adopted workers, which is fine

            if (by_pid.count(pid)) {
                Worker* w = by_pid[pid]; by_pid.erase(pid);
                close(w->pidfd);
                w->pidfd = -1;
                auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::system_clock::now().time_since_epoch()).count();
                std::cout << "REAP " << pid << " " << ns << std::endl;
                kill(-pid, SIGKILL);
                std::string reason = "Crashed";
                if (w->froze) {
                    reason = "Froze";
                } else if (!w->memory_max.empty() && oom_kills(w->live_cgroup) > w->oom_seen) {
                    reason = "Out of memory";
                    std::cout << "[" << w->name << "] ran out of memory (limit "
                              << w->memory_max << ")" << std::endl;
                } else if (!ours) {
                    reason = "Unknown";   // adopted: only a parent gets the exit code
                } else if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
                    reason = "Exited";    // finished normally, exit code 0
                }
                w->froze = false;
                db_save_restart(w->name, reason);
                auto ran = std::chrono::duration_cast<std::chrono::seconds>(Clock::now() - w->started).count();
                if (ran >= 10) w->delay = 1;
                std::cout << "[" << w->name << "] died after " << ran << "s, restart in " << w->delay << "s" << std::endl;
                w->restart_at = Clock::now() + std::chrono::seconds(w->delay);
                w->delay = std::min(w->delay * 2, 30);
                w->pid = -1;
            }
        }

        // 4. kill workers that are frozen
        check_heartbeats(workers);
        check_logs(workers);

        // 5. restart anyone whose backoff is over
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