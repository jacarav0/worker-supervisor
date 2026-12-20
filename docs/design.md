## Goal
Worker Supervisor keeps long-running programs, such as AI agents,
bots and scrapers, running on a single Linux machine. When a worker
crashes, it restarts it with backoff, cleans up everything the worker
started, and remembers its state across supervisor restarts.

Planned: detect workers that are alive but stuck, track per-worker
stats, and notify you when something goes wrong.

## Non-goals
- **Multiple machines.** It runs workers on one host. Scheduling across
  a cluster is what Kubernetes and Nomad do, and adds networking and
  consensus problems this project doesn't need.
- **Windows or macOS.** It relies on Linux features: fork/exec,
  process groups, and later pidfd and cgroups.
- **Replacing systemd.** It doesn't boot the machine or manage system
  services. It's meant to run *under* systemd, managing your own workers.

  ## Architecture 
  Load config: load() reads workers.toml into a list of Worker structs.
    Clean up leftovers: on startup, kill workers left behind from a previous supervisor crash, using pids from state.db.
    Spawn: spawn() forks, puts the child in its own process group, sets cwd and env, and runs the command with sh -c "exec ...".
    Watch: the main loop calls waitpid(-1, WNOHANG) to see which worker died.
    Restart with backoff: wait 1s, 2s, 4s... up to a cap, then call spawn() again.
    Save state: db_save() writes name, pid and restarts to SQLite after every change.
    Shut down: on Ctrl+C, send SIGTERM to every process group, then SIGKILL after 5 seconds.
### Process groups for cleanup
- **Chose:** each worker gets its own process group; we signal the whole group with kill(-pid).
- **Alternative:** kill only the worker's pid.
- **Why:** killing one pid left its children (like `sleep`) running as orphans. kill_test.sh caught 15 strays before this fix.
### SQLite for state
- **Chose:** store each worker's name, pid and restart count in SQLite (state.db).
- **Alternative:** a JSON file, or keep state only in memory.
- **Why:** in-memory state is lost when the supervisor crashes, so it can't find
  leftover workers. A JSON file can be half-written if we crash mid-save.
  SQLite writes are atomic: each change either fully happens or doesn't.

### Run commands through `sh -c "exec ..."`
- **Chose:** run each worker's command through /bin/sh, with `exec` in front.
- **Alternative:** split the command into arguments and call execvp directly.
- **Why:** sh lets configs use normal shell syntax (`python3 bot.py --id 1`),
  like systemd and Docker. `exec` makes the shell replace itself, so the pid
  we watch is the real worker. Safe because only the owner writes the config.

### TOML config
- **Chose:** TOML, parsed with toml++.
- **Alternative:** a plain text file with one command per line.
- **Why:** each worker needs its own folder and environment variables,
  which a one-line format can't express cleanly. TOML is human-readable and
  is used by tools like Cargo.

### Exponential backoff
- **Chose:** wait 1s, 2s, 4s... up to a cap before restarting.
- **Alternative:** restart immediately.
- **Why:** a worker that crashes on startup would otherwise restart in a tight
  loop and burn CPU. Backoff gives the problem time to clear.

### Polling with waitpid (to change in v2)
- **Chose:** a loop that checks waitpid(-1, WNOHANG), then sleeps.
- **Alternative:** event-driven with pidfd and epoll.
- **Why:** simplest correct version first. Cost: measured median of 35 ms
  to notice a death. v2 replaces it and re-measures.
  ## Known limits
- **Polling delay:** the loop notices a dead worker after a median of 35 ms
  (bench.sh, 21 samples). Fixed in v2 with pidfd.
- **Leftovers are killed, not adopted:** if the supervisor crashes, it kills
  surviving workers on restart instead of reconnecting to them. Planned for v2.
- **No hang detection:** a worker that is alive but stuck is not noticed.
- **No resource limits:** a worker can use unlimited CPU or memory (cgroups, later).
- **Logs:** worker output goes to the supervisor's stdout, with no files or size caps.

## Testing
- **tests/kill_test.sh:** starts 3 workers, kills random ones with kill -9
  20 times, then checks that all 3 come back, nothing is left after shutdown,
  and no child processes are orphaned.
- **tests/bench.sh:** measures the time from kill -9 to the supervisor
  noticing the death, and reports the median and p99.