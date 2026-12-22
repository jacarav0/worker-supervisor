# worker-supervisor

## About

One line pitch: This worker manager is a tool for automating development, including scaling and containerized applications.

## The Problem

When you run a lot of bots, scripts, on a machine, you run into the problem of becoming a manager and making sure everything is running, and whether everything is worth running simultaneously.

## What it does today


- Runs many workers from one TOML file, each with its own command, folder and environment variables
- Restarts crashed workers, waiting longer after each repeated crash (1s, 2s, 4s, up to 30s)
- Stops everything cleanly on Ctrl+C, and force-kills workers that ignore it after 5 seconds
- Saves worker state in SQLite and cleans up leftover workers if the supervisor itself crashed

## Roadmap


- [ ] Keep healthy workers running when the supervisor restarts
- [ ] Detect workers that are frozen but still running
- [ ] Memory and runtime limits per worker
- [ ] Web dashboard

 ## Quickstart

Needs Linux (or WSL2 on Windows), kernel 5.3+.

```bash
sudo apt install build-essential cmake git libsqlite3-dev
git clone https://github.com/jacarav0/worker-supervisor.git
cd worker-supervisor
cmake -S . -B build
cmake --build build
```

Create `workers.toml`:

(your example config)

Run it:

make .build && ./test_sh

You should see:

(real output)

## Tests

```bash
./tests/kill_test.sh
```

Kills workers at random and checks that they all come back with no orphans.

