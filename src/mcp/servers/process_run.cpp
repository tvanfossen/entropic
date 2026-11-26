// SPDX-License-Identifier: Apache-2.0
/**
 * @file process_run.cpp
 * @brief One child process under a deadline and the run's cancel token, in
 *        its own process group (gh#140, from bash.cpp v2.13.0).
 * @version 2.14.8
 */

#include "process_run.h"

#include <entropic/types/logging.h>
#include <entropic/types/run_scope.h>

#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstring>
#include <thread>

#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;  // NOLINT — POSIX, for posix_spawn

static auto logger = entropic::log::get("mcp.process");

namespace entropic {

// ── Running one command (v2.13.0, shared since v2.14.8) ─────────
//
// popen() gave no handle on the process: `timeout_` was stored and never
// read, `sleep 30` held the tool call (and the run thread under it) for
// 30 s, a background child that inherited stdout kept the read loop open
// for its whole life, and one that did not simply outlived the call. The
// command now leads its OWN process group, so the whole tree can be killed
// as one: on the deadline, and — for anything left running — when the
// shell exits.

namespace {

using Clock = std::chrono::steady_clock;

/// @brief Read-back allowance after the group is killed, for output
/// already in the pipe. A writer OUTSIDE the group (a command that called
/// setsid) can hold the pipe open forever; this bounds the wait for it.
constexpr std::chrono::milliseconds kDrainGrace{2000};

/// @brief Poll granularity while the command runs (ms).
constexpr int kPollMs = 50;


/**
 * @brief stdin from /dev/null, stdout+stderr to the pipe, own process group.
 * @param[out] actions File actions to initialize.
 * @param[out] attr Spawn attributes to initialize.
 * @param write_fd The pipe's write end.
 * @utility
 * @version 2.14.8
 */
void init_spawn_io(posix_spawn_file_actions_t& actions,
                   posix_spawnattr_t& attr, int write_fd) {
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null",
                                     O_RDONLY, 0);
    posix_spawn_file_actions_adddup2(&actions, write_fd, STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&actions, write_fd, STDERR_FILENO);
    posix_spawnattr_init(&attr);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP);
    posix_spawnattr_setpgroup(&attr, 0);  // pgid = the child's own pid
}

/**
 * @brief Spawn @p argv as the leader of a NEW process group.
 *
 * stdout AND stderr go to one pipe. stdin is /dev/null: a tool call is not
 * interactive and must not read the host's terminal. That also matters for
 * git, whose credential prompt would otherwise wait on the terminal. The
 * pipe is O_CLOEXEC so a child another thread spawns concurrently cannot
 * inherit (and hold open) this command's write end. `argv[0]` is looked up
 * on PATH. No shell parses anything.
 *
 * @param argv Program and arguments.
 * @param tag Log prefix ("bash", "git").
 * @param[out] read_fd The parent's read end, or -1 on failure.
 * @return The child pid, which is also its process-group id, or -1 on
 *         failure.
 * @req REQ-MCP-023
 * @version 2.14.8
 */
pid_t spawn_argv(const std::vector<std::string>& argv, const std::string& tag,
                 int& read_fd) {
    int fds[2] = {-1, -1};
    read_fd = -1;
    if (::pipe2(fds, O_CLOEXEC) != 0) {
        logger->error("{}: pipe2 failed: {}", tag, std::strerror(errno));
        return -1;
    }
    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attr;
    init_spawn_io(actions, attr, fds[1]);
    std::vector<char*> args;
    for (const auto& a : argv) { args.push_back(const_cast<char*>(a.c_str())); }
    args.push_back(nullptr);
    pid_t pid = -1;
    int rc = ::posix_spawnp(&pid, args[0], &actions, &attr, args.data(),
                            environ);
    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&actions);
    ::close(fds[1]);
    if (rc != 0) {
        logger->error("{}: posix_spawn failed: {}", tag, std::strerror(rc));
        ::close(fds[0]);
        pid = -1;
    }
    read_fd = pid > 0 ? fds[0] : -1;
    return pid;
}

/**
 * @brief Read whatever the pipe holds, waiting at most `wait_ms`.
 * @param fd Read end.
 * @param out Output accumulator.
 * @param wait_ms poll() timeout.
 * @return false once the pipe is at EOF (every writer is gone).
 * @req REQ-MCP-023
 * @version 2.13.0
 */
bool pump(int fd, std::string& out, int wait_ms) {
    pollfd pfd{fd, POLLIN, 0};
    if (::poll(&pfd, 1, wait_ms) <= 0) {
        return true;  // nothing yet (or EINTR): still open
    }
    std::array<char, 4096> buf{};
    ssize_t n = ::read(fd, buf.data(), buf.size());
    if (n > 0) {
        out.append(buf.data(), static_cast<size_t>(n));
    }
    return n > 0 || (n < 0 && (errno == EINTR || errno == EAGAIN));
}

/**
 * @brief Has the shell exited? Leaves it a ZOMBIE (WNOWAIT).
 *
 * Not reaping here is deliberate: the shell's pid is also its
 * process-group id, and an unreaped pid cannot be reused — so the group
 * kill that follows cannot hit an unrelated process. ECHILD (a host that
 * set SIGCHLD to SIG_IGN, so the kernel reaped it already) counts as
 * exited rather than spinning to the deadline.
 *
 * @param pid The shell.
 * @return true when it has exited.
 * @req REQ-MCP-023
 * @version 2.13.0
 */
bool process_exited(pid_t pid) {
    siginfo_t info{};
    int rc = ::waitid(P_PID, static_cast<id_t>(pid), &info,
                      WEXITED | WNOHANG | WNOWAIT);
    return (rc == 0 && info.si_pid == pid) || (rc == -1 && errno == ECHILD);
}

/**
 * @brief Why a running shell should stop being waited on (gh#172).
 * @version 2.14.0
 */
enum class ProcStop {
    running,    ///< Keep waiting
    exited,     ///< The shell finished on its own
    deadline,   ///< mcp.bash.timeout_seconds ran out
    cancelled   ///< The run executing this tool call was interrupted
};

/**
 * @brief One poll's verdict: exited, out of time, cancelled, or running.
 *
 * gh#172: the run's cancel token is polled on the same cadence as the
 * deadline, so `entropic_interrupt_session` stops a shell command within
 * kPollMs instead of waiting out the tool timeout. No run scope on this
 * thread (a plain API call, a test) reads as not cancelled.
 *
 * @param pid The shell.
 * @param deadline When the command's time is up.
 * @return The stop reason, or running.
 * @req REQ-MCP-023
 * @req REQ-LOOP-006
 * @version 2.14.0
 */
ProcStop poll_stop(pid_t pid, Clock::time_point deadline) {
    ProcStop stop = ProcStop::running;
    if (process_exited(pid)) {
        stop = ProcStop::exited;
    } else if (entropic::current_run_cancelled()) {
        stop = ProcStop::cancelled;
    } else if (Clock::now() >= deadline) {
        stop = ProcStop::deadline;
    }
    return stop;
}

/**
 * @brief Collect output until the shell exits, the deadline passes, or the
 *        run is cancelled.
 * @param pid The shell.
 * @param fd Read end.
 * @param deadline When the command's time is up.
 * @param out Output accumulator.
 * @return Why waiting stopped.
 * @req REQ-MCP-023
 * @version 2.14.0
 */
ProcStop collect_until_exit(pid_t pid, int fd, Clock::time_point deadline,
                             std::string& out) {
    bool open = true;
    ProcStop stop = ProcStop::running;
    while (stop == ProcStop::running) {
        if (open) {
            open = pump(fd, out, kPollMs);
        } else {
            // The shell closed its output but is still running.
            std::this_thread::sleep_for(std::chrono::milliseconds(kPollMs));
        }
        stop = poll_stop(pid, deadline);
    }
    return stop;
}

/**
 * @brief Read what the pipe still holds once the group is dead.
 *
 * Bounded by kDrainGrace: only a process that left the group can still
 * hold the write end, and it is not ours to wait for.
 *
 * @param fd Read end.
 * @param out Output accumulator.
 * @param tag Log prefix.
 * @req REQ-MCP-023
 * @version 2.14.8
 */
void drain(int fd, std::string& out, const std::string& tag) {
    const auto until = Clock::now() + kDrainGrace;
    bool open = true;
    while (open && Clock::now() < until) {
        open = pump(fd, out, kPollMs);
    }
    if (open) {
        logger->warn("{}: output pipe still open {} ms after the process "
                     "group was killed — a process that left the group "
                     "holds it; returning without its output",
                     tag, kDrainGrace.count());
    }
}

/**
 * @brief Reap the shell and translate its status.
 * @param pid The shell.
 * @return Exit status; 128+N when killed by signal N (the shell
 *         convention); -1 when it could not be reaped.
 * @req REQ-MCP-023
 * @version 2.13.0
 */
int reap(pid_t pid) {
    int status = 0;
    pid_t rc = -1;
    do {
        rc = ::waitpid(pid, &status, 0);
    } while (rc == -1 && errno == EINTR);
    int code = -1;
    if (rc == pid && WIFEXITED(status)) {
        code = WEXITSTATUS(status);
    } else if (rc == pid && WIFSIGNALED(status)) {
        code = 128 + WTERMSIG(status);
    }
    return code;
}

}  // namespace

/**
 * @brief Run one command to completion or to its deadline.
 *
 * Whichever comes first, the command's process group is SIGKILLed before
 * returning: on the deadline that stops the command; on a normal exit it
 * stops whatever the command left running in the background. The shell
 * is then reaped, so nothing is left behind — no orphans, no zombies.
 *
 * v2.14.8 (gh#140): shared by bash and git, which used a blocking waitpid
 * with no deadline, so a hung git held the turn forever.
 *
 * @param argv Program and arguments.
 * @param timeout_s Wall-clock limit in seconds.
 * @param tag Log prefix ("bash", "git").
 * @return The run's output, exit code, and whether it timed out or was
 *         cancelled.
 * @req REQ-MCP-023
 * @version 2.14.8
 */
ProcessRun run_process(const std::vector<std::string>& argv, int timeout_s,
                       const std::string& tag) {
    ProcessRun run;
    const auto start = Clock::now();
    int fd = -1;
    const pid_t pid = spawn_argv(argv, tag, fd);
    if (pid < 0) {
        run.output = "Failed to start " + (argv.empty() ? std::string("") : argv[0]);
        return run;
    }
    const auto stop = collect_until_exit(
        pid, fd, start + std::chrono::seconds(timeout_s), run.output);
    run.timed_out = stop == ProcStop::deadline;
    run.cancelled = stop == ProcStop::cancelled;
    // The whole group: a timed-out or cancelled tree, or what a finished
    // command left running in the background.
    ::kill(-pid, SIGKILL);
    drain(fd, run.output, tag);
    ::close(fd);
    run.exit_code = reap(pid);
    run.elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        Clock::now() - start).count();
    return run;
}

}  // namespace entropic
