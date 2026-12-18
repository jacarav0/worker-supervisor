#include <unistd.h>
#include <sys/wait.h>
#include <chrono>
#include <thread>
#include <cstdio>
#include <algorithm>

using Clock = std::chrono::steady_clock;

pid_t spawn(char* const argv[]) {
    pid_t pid = fork();
    if (pid == 0) { execvp(argv[0], argv); perror("execvp"); _exit(127); }
    return pid;
}

int main() {
    char* argv[] = {(char*)"sleep", (char*)"5", nullptr};
    int delay = 1;                       // seconds
    const int max_delay = 30;
    while (true) {
        auto start = Clock::now();
        pid_t pid = spawn(argv);
        if (pid < 0) { perror("fork"); return 1; }
        printf("started pid=%d\n", pid);

        int status;
        waitpid(pid, &status, 0);
        auto ran = std::chrono::duration_cast<std::chrono::seconds>(Clock::now() - start).count();
        printf("pid=%d died after %lds\n", pid, (long)ran);

        if (ran >= 10) delay = 1;        // it was healthy, reset backoff
        printf("restarting in %ds\n", delay);
        std::this_thread::sleep_for(std::chrono::seconds(delay));
        delay = std::min(delay * 2, max_delay);
    }
}