#include <sys/syscall.h>
#include <sys/wait.h>
#include <poll.h>
#include <unistd.h>
#include <cstdio>

int main() {
    pid_t pid = fork();
    if (pid == 0) { sleep(2); _exit(0); }   // child: live 2s, then exit

    int pfd = syscall(SYS_pidfd_open, pid, 0);
    if (pfd < 0) { perror("pidfd_open"); return 1; }

    struct pollfd p = { pfd, POLLIN, 0 };
    printf("waiting...\n");
    poll(&p, 1, -1);                  // -1 = sleep until something happens
    waitpid(pid, nullptr, 0);         // reap it
    printf("child %d exited\n", pid);
    close(pfd);
}