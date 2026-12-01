// SPDX-License-Identifier: Apache-2.0
/**
 * @file transport_stdio.cpp
 * @brief StdioTransport implementation.
 * @version 1.8.7
 */

#include <entropic/mcp/transport_stdio.h>
#include <entropic/types/logging.h>
#include <entropic/types/run_scope.h>

#include <cerrno>
#include <cstring>
#include <chrono>

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {
/**
 * @brief Ignore SIGPIPE globally (write to dead pipe returns EPIPE).
 * @req REQ-MCP-025
 * @version 1.8.7
 */
struct IgnoreSigpipe {
    /**
     * @brief Install SIGPIPE handler at static init.
     * @utility
     * @version 1.8.7
     */
    IgnoreSigpipe() { signal(SIGPIPE, SIG_IGN); }
};
static IgnoreSigpipe ignore_sigpipe;
} // namespace

extern char** environ;

static auto logger = entropic::log::get("mcp.transport.stdio");

namespace entropic {

/**
 * @brief Sanitize a display_name for use as a log-line bracket label.
 *
 * Rich-based TUI consumers (and any markdown renderer) interpret
 * substrings of the shape `[/foo]` as BBCode close tags and strip
 * surrounding markup. A registered server name that started with
 * `/` (e.g. by accident or by a path-like identifier) would
 * therefore corrupt the consumer's terminal output. We also strip
 * `[`, `]`, and control characters that could confuse downstream
 * loggers. Falls back to "server" if the input sanitizes to empty.
 *
 * @param raw Caller-supplied display name (or command for fallback).
 * @return The name with any leading slash, all brackets and all control
 *         characters removed — safe to embed in `[<name>]` log/UI
 *         markup; the literal "server" when sanitizing leaves nothing.
 * @req REQ-MCP-025
 * @version 2.1.5
 */
static std::string sanitize_display_name(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    for (char c : raw) {
        if (out.empty() && c == '/') { continue; }
        if (c == '[' || c == ']') { continue; }
        if (static_cast<unsigned char>(c) < 0x20 || c == 0x7f) { continue; }
        out.push_back(c);
    }
    return out.empty() ? std::string{"server"} : out;
}

/**
 * @brief Construct with command, arguments, and environment.
 * @param command Executable to spawn.
 * @param args Command-line arguments.
 * @param env Environment variable overrides.
 * @param default_timeout_ms Default request timeout.
 * @req REQ-MCP-025
 * @version 2.1.5-hard
 */
StdioTransport::StdioTransport(
    std::string command,
    std::vector<std::string> args,
    std::map<std::string, std::string> env,
    uint32_t default_timeout_ms)
    : display_name_(sanitize_display_name(command)),
      command_(std::move(command)),
      args_(std::move(args)),
      env_(std::move(env)),
      default_timeout_ms_(default_timeout_ms) {}

/**
 * @brief Construct with explicit display name (gh#19, v2.1.5).
 *
 * Use this overload when registering an MCP server so stderr lines
 * carry the registered server name instead of the resolved spawn
 * command.
 *
 * @param display_name Bracketed label for stderr/lifecycle logs.
 * @param command Executable to spawn.
 * @param args Command-line arguments.
 * @param env Environment variable overrides.
 * @param default_timeout_ms Default request timeout.
 * @req REQ-MCP-025
 * @version 2.1.5-hard
 */
StdioTransport::StdioTransport(
    std::string display_name,
    std::string command,
    std::vector<std::string> args,
    std::map<std::string, std::string> env,
    uint32_t default_timeout_ms)
    : display_name_(sanitize_display_name(
          display_name.empty() ? command : std::move(display_name))),
      command_(std::move(command)),
      args_(std::move(args)),
      env_(std::move(env)),
      default_timeout_ms_(default_timeout_ms) {}

/**
 * @brief Destructor — ensures child is cleaned up.
 * @req REQ-MCP-025
 * @version 1.8.7
 */
StdioTransport::~StdioTransport() {
    close();
}

/**
 * @brief Create all three pipe pairs for child communication.
 * @param[out] fds Array of 6 fds: stdin_r, stdin_w, stdout_r, stdout_w, stderr_r, stderr_w.
 * @return true if all pipes created successfully.
 * @req REQ-MCP-025
 * @version 1.8.8
 */
bool StdioTransport::create_all_pipes(int (&fds)[6]) {
    bool ok = create_pipe(fds[0], fds[1]) &&
              create_pipe(fds[2], fds[3]) &&
              create_pipe(fds[4], fds[5]);
    if (!ok) {
        logger->error("Failed to create pipes: {}", strerror(errno));
        for (auto& fd : fds) { close_fd(fd); }
    }
    return ok;
}

/**
 * @brief Spawn child process and open pipes.
 * @return true on success.
 * @req REQ-MCP-025
 * @version 2.12.1
 */
bool StdioTransport::open() {
    // gh#150: clear FIRST, and on both paths. open() means "I want this
    // usable"; returning a transport that silently drops every call is
    // never the useful reading. The early return below is why placing
    // this after it would have left a live-but-latched transport stuck.
    cancel_flag_.store(false, std::memory_order_release);

    if (connected_) {
        return true;
    }

    if (!open_child_process()) {
        return false;
    }

    connected_ = true;
    stderr_thread_ = std::thread(
        &StdioTransport::stderr_reader_loop, this);

    logger->info("Spawned child process PID {} for '{}' (cmd: {})",
                 child_pid_, display_name_, command_);
    return true;
}

/**
 * @brief Spawn child process with pipes (open helper).
 * @return true on success (stdin_fd_, stdout_fd_, stderr_fd_ set).
 * @req REQ-MCP-025
 * @version 1.8.7
 */
bool StdioTransport::open_child_process() {
    int fds[6] = {-1, -1, -1, -1, -1, -1};
    if (!create_all_pipes(fds)) {
        return false;
    }

    auto env_strs = build_env();
    bool ok = spawn_child(fds[0], fds[3], fds[5], env_strs);

    // Close child-side pipe ends in parent
    close_fd(fds[0]);
    close_fd(fds[3]);
    close_fd(fds[5]);

    if (!ok) {
        close_fd(fds[1]);
        close_fd(fds[2]);
        close_fd(fds[4]);
        return false;
    }

    stdin_fd_ = fds[1];
    stdout_fd_ = fds[2];
    stderr_fd_ = fds[4];
    return true;
}

/**
 * @brief Send SIGTERM, reap the child, join the stderr pump, close pipes.
 * @req REQ-MCP-025
 * @version 2.13.0
 */
void StdioTransport::close() {
    connected_ = false;

    terminate_child();

    // gh#158 (v2.13.0): JOIN BEFORE CLOSING, not after. `close_fd` writes
    // `stderr_fd_ = -1` while `stderr_reader_loop` is still polling and
    // reading that same member — a data race on an int and a read from an
    // fd number that may already have been reused by another thread's
    // open(). ThreadSanitizer reports it at close_fd's assignment. The loop
    // exits on `connected_` (false above) or on the child's EOF, so the
    // join costs at most one 500ms poll slice, which `terminate_child`'s
    // 3s reap has usually already absorbed.
    if (stderr_thread_.joinable()) {
        stderr_thread_.join();
    }

    close_fd(stdin_fd_);
    close_fd(stdout_fd_);
    close_fd(stderr_fd_);

    logger->info("Closed stdio transport for '{}'", display_name_);
}

/**
 * @brief Send JSON-RPC request via stdin, read response from stdout.
 * @param request_json JSON-RPC request string.
 * @param timeout_ms Timeout in ms (0 = the transport's default).
 * @return The child's newline-delimited response line; an empty string
 *         when the transport is disconnected, an interrupt is pending,
 *         the write failed, or the read timed out — an empty return is
 *         what the client turns into a typed error envelope rather than
 *         a hang. An abandoned read marks the pipe DESYNCED so the next
 *         request drains whatever the server eventually answered rather
 *         than reading it as its own result (gh#158).
 * @req REQ-MCP-025
 * @req REQ-MCP-026
 * @version 2.13.0 [reviewed]
 */
std::string StdioTransport::send_request(
    const std::string& request_json,
    uint32_t timeout_ms) {

    if (!connected_ || request_cancelled()) {
        return "";
    }

    uint32_t actual_timeout = timeout_ms > 0
        ? timeout_ms : default_timeout_ms_;

    std::lock_guard<std::mutex> lock(io_mutex_);

    if (desynced_) {
        int dropped = drain_orphaned_responses();
        desynced_ = false;
        logger->warn("Discarded {} orphaned response line(s) from '{}' "
                     "before sending the next request", dropped,
                     display_name_);
    }

    std::string msg = request_json + "\n";
    ssize_t written = ::write(stdin_fd_, msg.data(), msg.size());
    if (written < 0 || static_cast<size_t>(written) != msg.size()) {
        logger->error("Write to child stdin failed: {}",
                      strerror(errno));
        connected_ = false;
        return "";
    }

    // gh#158: the request is on the wire. Anything other than a complete
    // line back means we walked away from a reply the server will still
    // send, so mark the pipe desynced and let the next caller drain it.
    auto response = read_line(stdout_fd_, actual_timeout);
    desynced_ = response.empty();
    return response;
}

/**
 * @brief Discard replies left over from an abandoned request — see header.
 * @return Number of orphaned lines discarded.
 * @req REQ-MCP-026
 * @req REQ-MCP-025
 * @version 2.13.0
 */
int StdioTransport::drain_orphaned_responses() {
    constexpr int kMaxLines = 64;
    constexpr size_t kMaxBytes = 1u << 20;  // 1 MiB
    int lines = 0;
    size_t bytes = 0;
    while (lines < kMaxLines && bytes < kMaxBytes) {
        struct pollfd pfd{stdout_fd_, POLLIN, 0};
        if (::poll(&pfd, 1, 0) <= 0) { break; }
        char ch = 0;
        if (::read(stdout_fd_, &ch, 1) <= 0) { break; }
        ++bytes;
        if (ch == '\n') { ++lines; }
    }
    return lines;
}

/**
 * @brief Check if child process is alive via kill(pid, 0).
 * @return true if connected.
 * @req REQ-MCP-025
 * @version 1.8.7
 */
bool StdioTransport::is_connected() const {
    if (!connected_) {
        return false;
    }
    if (child_pid_ > 0 && kill(child_pid_, 0) == 0) {
        return true;
    }
    return false;
}

/**
 * @brief Cancel any in-flight read by tripping cancel_flag_.
 *
 * read_line / poll_until_ready short-circuit the next poll tick so
 * the pending send_request returns empty within ~50ms (one poll
 * slice). Subsequent send_request calls also early-exit until the
 * flag is cleared by clear_interrupt() or by a successful open().
 *
 * This is what bounds Ctrl+C to ~100ms instead of waiting out a
 * transport timeout.
 *
 * gh#150: this doc previously said the flag was "cleared implicitly by
 * a successful open()". It was not, and nothing else cleared it either
 * — the flag was a latch, and one interrupt disabled the transport for
 * the life of the process. The claim is now true because open() and
 * clear_interrupt() below actually implement it. The comment is called
 * out rather than quietly corrected because it cost the reporting
 * consumer a debugging session pointed at the wrong subsystem.
 *
 * @req REQ-MCP-025
 * @version 2.12.1
 */
void StdioTransport::interrupt() {
    cancel_flag_.store(true, std::memory_order_release);
}

/**
 * @brief Release the cancel flag so subsequent calls are attempted.
 *
 * Driven by AgentEngine::reset_interrupt() at the start of a run, which
 * is what scopes an interrupt to one run instead of to the process.
 *
 * @req REQ-MCP-025
 * @version 2.12.1
 */
void StdioTransport::clear_interrupt() {
    cancel_flag_.store(false, std::memory_order_release);
}

/**
 * @brief Whether calls are currently being short-circuited.
 * @return true while the cancel flag is set.
 * @req REQ-MCP-025
 * @version 2.12.1
 */
bool StdioTransport::is_interrupted() const {
    return cancel_flag_.load(std::memory_order_acquire);
}

/**
 * @brief Whether THIS request should abort (gh#158, v2.13.0).
 *
 * Two independent reasons, and they mean different things.
 *
 * `cancel_flag_` is the HANDLE-WIDE latch gh#150 built: set by
 * `ServerManager::interrupt_external_tools()` on every transport at once,
 * which is what `entropic_interrupt()` ("stop everything") wants.
 *
 * `current_run_cancelled()` is the token of the run that issued THIS call,
 * published to this thread by the engine (`RunCancelScope`). Once runs are
 * keyed per session, `entropic_interrupt_session("A")` must abort A's
 * in-flight tool call and leave B's alone — so it sets only A's token and
 * never touches the latch. Reaching for the latch there would abort B and
 * hand it an empty result indistinguishable from a real one, which is the
 * gh#150 defect arriving through a different door.
 *
 * A transport used outside any run (discovery, the initialize handshake)
 * sees no token and is governed by the latch alone, exactly as before.
 *
 * @return true when this request must stop.
 * @req REQ-MCP-025
 * @version 2.13.0
 */
bool StdioTransport::request_cancelled() const {
    return cancel_flag_.load(std::memory_order_acquire)
        || entropic::current_run_cancelled();
}

/**
 * @brief Build a NULL-terminated argv from command + args.
 * @param command Executable.
 * @param args Argument list.
 * @return char* vector (pointers into command/args; must outlive use).
 * @req REQ-MCP-025
 * @version 2.3.7
 */
static std::vector<char*> build_argv(const std::string& command,
                                     const std::vector<std::string>& args) {
    std::vector<char*> argv;
    argv.push_back(const_cast<char*>(command.c_str()));
    for (const auto& arg : args) {
        argv.push_back(const_cast<char*>(arg.c_str()));
    }
    argv.push_back(nullptr);
    return argv;
}

/**
 * @brief Build a NULL-terminated envp from env strings.
 * @param env_strs "KEY=VALUE" strings.
 * @return char* vector (pointers into env_strs; must outlive use).
 * @req REQ-MCP-025
 * @version 2.3.7
 */
static std::vector<char*> build_envp(
    const std::vector<std::string>& env_strs) {
    std::vector<char*> envp;
    for (const auto& e : env_strs) {
        envp.push_back(const_cast<char*>(e.c_str()));
    }
    envp.push_back(nullptr);
    return envp;
}

/**
 * @brief Spawn child process using posix_spawn with file actions.
 *
 * v2.14.1: the child starts in `working_dir_` when one is set. gh#166 added
 * the field and every caller set it — to the server set's root, so a
 * workspace's servers would start in their repository — but the spawn
 * never applied it, and every external server inherited the HOST's cwd.
 *
 * @param stdin_r Child stdin read end (dup2'd to STDIN_FILENO).
 * @param stdout_w Child stdout write end (dup2'd to STDOUT_FILENO).
 * @param stderr_w Child stderr write end (dup2'd to STDERR_FILENO).
 * @param env_strs Merged environment strings.
 * @return true on success, child_pid_ set.
 * @req REQ-MCP-025
 * @version 2.14.1
 */
bool StdioTransport::spawn_child(
    int stdin_r, int stdout_w, int stderr_w,
    const std::vector<std::string>& env_strs) {

    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, stdin_r, STDIN_FILENO);
    posix_spawn_file_actions_adddup2(&actions, stdout_w, STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&actions, stderr_w, STDERR_FILENO);
    if (!working_dir_.empty()) {
        posix_spawn_file_actions_addchdir_np(&actions, working_dir_.c_str());
    }

    auto argv = build_argv(command_, args_);
    auto envp = build_envp(env_strs);

    int err = posix_spawnp(
        &child_pid_, command_.c_str(), &actions,
        nullptr, argv.data(), envp.data());

    posix_spawn_file_actions_destroy(&actions);

    if (err != 0) {
        logger->error("posix_spawnp failed for '{}' (cmd: {}, cwd: '{}'): {}",
                      display_name_, command_, working_dir_, strerror(err));
        child_pid_ = -1;
        return false;
    }
    logger->info("Spawned '{}' (pid {}) in '{}'", display_name_, child_pid_,
                 working_dir_.empty() ? "<host cwd>" : working_dir_);
    return true;
}

/**
 * @brief Build merged environment for child process.
 *
 * Parent environment first, then the spec's overrides — which have
 * already had blocked variables filtered out at discovery time, so this
 * layer applies them verbatim.
 *
 * @return The merged environment as "KEY=VALUE" strings, ready for
 *         posix_spawn's envp.
 * @req REQ-MCP-025
 * @version 1.8.7
 */
std::vector<std::string> StdioTransport::build_env() const {
    std::map<std::string, std::string> merged;

    // Copy parent environment
    for (char** ep = environ; ep && *ep; ++ep) {
        std::string entry(*ep);
        auto eq = entry.find('=');
        if (eq != std::string::npos) {
            merged[entry.substr(0, eq)] = entry.substr(eq + 1);
        }
    }

    // Apply overrides
    for (const auto& [key, val] : env_) {
        merged[key] = val;
    }

    std::vector<std::string> result;
    result.reserve(merged.size());
    for (const auto& [key, val] : merged) {
        result.push_back(key + "=" + val);
    }
    return result;
}

/**
 * @brief Create pipe pair and set close-on-exec on both ends.
 * @param[out] read_fd Read end.
 * @param[out] write_fd Write end.
 * @return true on success.
 * @req REQ-MCP-025
 * @version 1.8.7
 */
bool StdioTransport::create_pipe(int& read_fd, int& write_fd) {
    int fds[2];
    if (::pipe(fds) != 0) {
        return false;
    }
    ::fcntl(fds[0], F_SETFD, FD_CLOEXEC);
    ::fcntl(fds[1], F_SETFD, FD_CLOEXEC);
    read_fd = fds[0];
    write_fd = fds[1];
    return true;
}

/**
 * @brief Poll fd for readability within remaining deadline.
 * @param fd File descriptor.
 * @param deadline Absolute deadline.
 * @return 1 if ready, 0 on timeout, -1 on error, -2 if slice expired.
 * @req REQ-MCP-025
 * @version 2.0.6-rc16
 */
int StdioTransport::poll_until_ready(
    int fd,
    std::chrono::steady_clock::time_point deadline) {

    auto remaining = std::chrono::duration_cast<
        std::chrono::milliseconds>(
        deadline - std::chrono::steady_clock::now());

    if (remaining.count() <= 0) {
        return 0;
    }

    // P1-10 (2.0.6-rc16): cap the single poll slice at 100ms so the
    // caller's cancel_flag_ is re-checked at least ten times/second.
    constexpr int kSliceMs = 100;
    int slice = static_cast<int>(remaining.count());
    if (slice > kSliceMs) { slice = kSliceMs; }

    struct pollfd pfd{fd, POLLIN, 0};
    int rc = ::poll(&pfd, 1, slice);
    if (rc == 0) {
        // Slice expired; report 0 only if the full deadline passed.
        if (std::chrono::steady_clock::now() < deadline) {
            return -2;  // caller retries after checking cancel_flag
        }
    }
    return rc;
}

/**
 * @brief Read a single newline-delimited line from fd using poll.
 *
 * All early-exit paths (cancel, timeout, read error) break to a single
 * terminal `return ""` to satisfy the ≤3 return gate.  Only a complete
 * newline-terminated line returns the accumulated string.
 *
 * @param fd File descriptor.
 * @param timeout_ms Timeout.
 * @return Line without newline, or empty on error/timeout/cancel.
 * @req REQ-MCP-025
 * @version 2.13.0
 */
std::string StdioTransport::read_line(int fd, uint32_t timeout_ms) {
    std::string line;
    auto deadline = std::chrono::steady_clock::now() +
                    std::chrono::milliseconds(timeout_ms);

    while (true) {
        // P1-10: short-circuit if the engine interrupted this request.
        if (request_cancelled()) {
            logger->info("Transport read cancelled by interrupt");
            break;
        }
        int ready = poll_until_ready(fd, deadline);
        if (ready == -2) { continue; }  // slice expired, re-check cancel
        if (ready <= 0) {
            if (ready == 0) { logger->warn("Read timeout after {}ms", timeout_ms); }
            break;
        }
        char ch = 0;
        if (::read(fd, &ch, 1) <= 0) { break; }
        if (ch == '\n') { return line; }
        line += ch;
    }
    return "";
}

/**
 * @brief Forward child stderr to spdlog WARNING.
 * @callback
 * @version 2.1.5
 */
void StdioTransport::stderr_reader_loop() {
    constexpr int poll_timeout_ms = 500;
    while (connected_) {
        struct pollfd pfd{stderr_fd_, POLLIN, 0};
        int ret = ::poll(&pfd, 1, poll_timeout_ms);
        if (ret <= 0) {
            continue;
        }

        char buf[1024];
        ssize_t n = ::read(stderr_fd_, buf, sizeof(buf) - 1);
        if (n <= 0) {
            break;
        }
        buf[n] = '\0';
        logger->warn("[{}] {}", display_name_, buf);
    }
}

/**
 * @brief Terminate and reap child process.
 * @req REQ-MCP-025
 * @version 1.8.7
 */
void StdioTransport::terminate_child() {
    if (child_pid_ <= 0) {
        return;
    }

    ::kill(child_pid_, SIGTERM);

    // Wait up to 3 seconds for graceful exit
    constexpr int max_wait_ms = 3000;
    constexpr int poll_interval_ms = 50;
    int waited = 0;
    while (waited < max_wait_ms) {
        int status = 0;
        pid_t result = ::waitpid(child_pid_, &status, WNOHANG);
        if (result == child_pid_) {
            child_pid_ = -1;
            return;
        }
        std::this_thread::sleep_for(
            std::chrono::milliseconds(poll_interval_ms));
        waited += poll_interval_ms;
    }

    // Force kill
    ::kill(child_pid_, SIGKILL);
    ::waitpid(child_pid_, nullptr, 0);
    logger->warn("Force-killed child PID {}", child_pid_);
    child_pid_ = -1;
}

/**
 * @brief Close a file descriptor if open, set to -1.
 * @param fd File descriptor reference.
 * @req REQ-MCP-025
 * @version 1.8.7
 */
void StdioTransport::close_fd(int& fd) {
    if (fd >= 0) {
        ::close(fd);
        fd = -1;
    }
}

} // namespace entropic
