// SPDX-License-Identifier: MIT
// Copyright (c) 2025 Joseph Ogle, Kunal Singh, and Deven Nasso

/**
 * TCP server that schedules CAN frames from text commands.
 *
 * Each client gets a handler thread. Delayed work waits on a timer thread, then
 * runs on priority workers (higher priority first, FIFO on a tie). A dedicated
 * sender thread transmits the frame: a raw CAN socket when USE_RAW_CAN is on,
 * otherwise cansend through a persistent shell or vfork/exec.
 *
 * The log file is SERVER_LOG_PATH, then LOG_PATH from the config, then ./server.log.
 * RESTART cleans up and execv's this binary with the same arguments.
 */



#include <stdio.h>
#include <stdlib.h>
#include <iostream>
#include <string>
#include <cstring>
#include <unistd.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netdb.h>
#include <arpa/inet.h>
#include <netinet/tcp.h>
#include <sys/wait.h>
#include <signal.h>
#include <cerrno>
#include <system_error>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <fstream>
#include <algorithm>
#include <array>
#include <optional>
#include <filesystem>
#include <format>
#include <thread>
#include <chrono>
#include <mutex>
#include <vector>
#include <queue>
#include <functional>
#include <condition_variable>
#include <atomic>
#include <sstream>
#include <unordered_map>
#include <memory>
#include <cctype>
#include <future>
#include <pthread.h>
#include <sched.h>
#include <time.h>
#include <linux/can.h>
#include <linux/can/raw.h>
#include <sys/ioctl.h>
#include <net/if.h>
#include <fcntl.h>

#define BACKLOG 10
#define MAXDATASIZE 10000

constexpr int MIN_RECURRING_INTERVAL_MS = 1;
constexpr size_t MAX_CONCURRENT_CLIENTS = 64;
constexpr size_t MAX_TASKS_PER_CLIENT = 256;
constexpr size_t MAX_PENDING_POOL_TASKS = 4096;
constexpr size_t MAX_CAN_SEND_QUEUE_SIZE = 1024;

// config file variables. parsed in main
int port = 0;
std::atomic<int> log_level{30}; //INFO == 10, WARNING == 20, ERROR == 30, DEBUG == 5, NOLOG == 100
const int INFO = 10;
const int WARNING = 20;
const int ERROR = 30;
const int DEBUG = 5;
const int NOLOG = 100;

const char* logLevelToString(int level) {
    switch (level) {
        case DEBUG:   return "DEBUG";
        case INFO:    return "INFO";
        case WARNING: return "WARNING";
        case ERROR:   return "ERROR";
        case NOLOG:   return "NOLOG";
        default:      return "UNKNOWN";
    }
}

std::optional<int> parseLogLevel(const std::string& levelStr) {
    if (levelStr == "DEBUG")   return DEBUG;
    if (levelStr == "INFO")    return INFO;
    if (levelStr == "WARNING") return WARNING;
    if (levelStr == "ERROR")   return ERROR;
    if (levelStr == "NOLOG")   return NOLOG;
    return std::nullopt;
}

bool sendAll(int fd, std::string_view data) {
    size_t totalSent = 0;
    while (totalSent < data.size()) {
        ssize_t n = ::send(fd, data.data() + totalSent, data.size() - totalSent, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) {
            return false;
        }
        totalSent += static_cast<size_t>(n);
    }
    return true;
}

// Flag to control whether to use raw CAN sockets or always use cansend
bool use_raw_can = false;

// Flag to control whether to use persistent shell for cansend
bool use_persistent_shell = false; // Default to false (use vfork/exec per send)

// Helper function to trim whitespace and invisible characters from string
std::string trim(const std::string& str) {
    size_t first = str.find_first_not_of(" \t\r\n\f\v");
    if (first == std::string::npos) return "";
    size_t last = str.find_last_not_of(" \t\r\n\f\v");
    return str.substr(first, last - first + 1);
}

struct ThreadInfo {
    std::thread::id id;
    std::string name;
    std::string status;
    std::chrono::steady_clock::time_point start_time; 
};

/** Mutex-protected list of live thread ids and names. */
class ThreadRegistry {
private:
    std::vector<ThreadInfo> threads;
    std::mutex mtx;

public:
    void add(const std::thread::id& id, const std::string& name) {
        std::lock_guard<std::mutex> lock(mtx);
        ThreadInfo info;
        info.id = id;
        info.name = name;
        info.status = "running";
        info.start_time = std::chrono::steady_clock::now();
        threads.push_back(info);
    }

    void remove(const std::thread::id& id) {
        std::lock_guard<std::mutex> lock(mtx);
        threads.erase(
            std::remove_if(threads.begin(), threads.end(),
                           [&id](const ThreadInfo& t) { return t.id == id; }),
            threads.end()
        );
    }

    void print() {
        std::lock_guard<std::mutex> lock(mtx);
        std::cout << "Active threads:\n";
        for (const auto& t : threads)
            std::cout << "  " << t.id << " (" << t.name << ")\n";
    }

    std::string toString() {
        std::lock_guard<std::mutex> lock(mtx);
        std::ostringstream oss;
        oss << "Active threads:\n";
        for (const auto& t : threads)
            oss << "  " << t.id << " (" << t.name << ")\n";
        return oss.str();
    }
};

// Global registry
ThreadRegistry registry;

// Global map to track PIDs to task IDs for error handling
std::unordered_map<pid_t, std::string> globalPidToTaskId;
std::mutex globalPidMutex;

// Error strings shown by LIST_TASKS. Guarded by globalErrorMutex.
std::unordered_map<std::string, std::string> globalTaskErrors;
std::mutex globalErrorMutex;

// Cached CAN RAW sockets per interface
std::unordered_map<std::string, int> globalCanSockets;
std::mutex globalCanSocketMutex;

void closeAllCanSockets() {
    std::lock_guard<std::mutex> lock(globalCanSocketMutex);
    for (auto& entry : globalCanSockets) {
        if (entry.second >= 0) {
            close(entry.second);
        }
    }
    globalCanSockets.clear();
}

// Forward declaration of PersistentShell (defined after logEvent)
struct PersistentShell;
extern PersistentShell globalPersistentShell;

// Forward declarations
bool runCansendFallback(const std::string& command,
                        const std::string& taskId,
                        const std::shared_ptr<std::atomic<bool>>& activeFlag);
bool sendCanFrameRaw(const std::string& interface, const std::string& frameStr, std::string& error);

// CAN Send Request structure for dedicated sender thread
struct CanSendRequest {
    std::string interface;
    std::string frameStr;
    std::string command;  // Full cansend command for fallback
    std::string taskId;
    std::shared_ptr<std::atomic<bool>> activeFlag;
    std::promise<bool> result;
    
    CanSendRequest(const std::string& iface, const std::string& frame, 
                   const std::string& cmd, const std::string& tid,
                   std::shared_ptr<std::atomic<bool>> active)
        : interface(iface), frameStr(frame), command(cmd), taskId(tid), activeFlag(std::move(active)) {}
};

// Global queue and synchronization for CAN sender thread
std::queue<std::unique_ptr<CanSendRequest>> canSendQueue;
std::mutex canSendQueueMutex;
std::condition_variable canSendQueueCV;
std::atomic<bool> canSenderThreadRunning{true};

// Configurable log path (can be set from config file or SERVER_LOG_PATH env var)
static std::string g_logPath;
static std::mutex g_logMutex;

// Flag to request a full server restart (from client command)
static std::atomic<bool> restartRequested{false};

// Flag set by signal handler or client SHUTDOWN command to request server shutdown
static std::atomic<bool> shutdownRequested{false};
static_assert(std::atomic<bool>::is_always_lock_free, "shutdownRequested must be lock-free for signal safety");
static std::atomic<int> listeningSocketFd{-1};

// Signal handler for SIGINT/SIGTERM to request graceful shutdown
void shutdown_handler(int) {
    shutdownRequested.store(true, std::memory_order_relaxed);
}

// Installed so SIGCHLD is caught. Reaping stays next to each vfork; a waitpid
// loop here races with that path.
void sigchld_handler(int s) {
    (void)s;
}

// Get sockaddr, IPv4 or IPv6
void* get_in_addr(struct sockaddr* sa) {
    if (sa->sa_family == AF_INET) {
        return &(((struct sockaddr_in*)sa)->sin_addr);
    }
    return &(((struct sockaddr_in6*)sa)->sin6_addr);
}

// Log events with timestamp
void logEvent(int level, const std::string& message) {
    if (level < log_level.load(std::memory_order_relaxed)) {
        return; // Skip logging if message severity is below configured log_level
    }

    std::lock_guard<std::mutex> logLock(g_logMutex);

    // Determine log path (env override allowed)
    std::string logPath;
    if (const char* env = std::getenv("SERVER_LOG_PATH")) {
        logPath = env;
    } else if (!g_logPath.empty()) {
        logPath = g_logPath;
    } else {
        #if defined(__arm__) || defined(__aarch64__) || defined(__ARM_ARCH)
            logPath = "server.log";
        #else
            logPath = "server.log";
        #endif
    }

    auto now = std::chrono::system_clock::now();
    auto in_time_t = std::chrono::system_clock::to_time_t(now);
    struct tm localTm{};
    localtime_r(&in_time_t, &localTm);

    std::filesystem::path p(logPath);
    std::error_code ec;
    auto dir = p.parent_path();

    // Ensure parent dir exists (best-effort)
    if (!dir.empty() && !std::filesystem::exists(dir, ec)) {
        if (!std::filesystem::create_directories(dir, ec)) {
            std::cerr << "Failed to create log directory '" << dir.string() << "': " << ec.message() << "\n";
            // fallback to stderr
            std::cerr << "[" << std::put_time(&localTm, "%Y-%m-%d %H:%M:%S") << "] [" << level << "] " << message << std::endl;
            return;
        } else {
            // best-effort make readable by shell
            chmod(dir.c_str(), 0755); // ignore failure
        }
    }

    std::ofstream log(logPath, std::ios::app);
    if (!log.is_open()) {
        std::cerr << "Failed to open log file '" << logPath << "': " << strerror(errno) << "\n";
        std::cerr << "[" << std::put_time(&localTm, "%Y-%m-%d %H:%M:%S") << "] [" << level << "] " << message << std::endl;
        return;
    }

    log << "[" << std::put_time(&localTm, "%Y-%m-%d %H:%M:%S") << "] [" << level << "] " << message << std::endl;
    log.flush();
    // ensure readable by shell
    chmod(logPath.c_str(), 0644); // ignore failure
}

void configureTcpKeepalive(int fd,
                           int idleSeconds = 60,
                           int intervalSeconds = 10,
                           int probeCount = 5) {
    int keepalive = 1;
    if (setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &keepalive, sizeof(keepalive)) == -1) {
        logEvent(WARNING, "Failed to enable SO_KEEPALIVE: " + std::string(strerror(errno)));
        return;
    }

#if defined(TCP_KEEPIDLE)
    if (setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idleSeconds, sizeof(idleSeconds)) == -1) {
        logEvent(WARNING, "Failed to set TCP_KEEPIDLE: " + std::string(strerror(errno)));
    }
#endif
#if defined(TCP_KEEPINTVL)
    if (setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &intervalSeconds, sizeof(intervalSeconds)) == -1) {
        logEvent(WARNING, "Failed to set TCP_KEEPINTVL: " + std::string(strerror(errno)));
    }
#endif
#if defined(TCP_KEEPCNT)
    if (setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &probeCount, sizeof(probeCount)) == -1) {
        logEvent(WARNING, "Failed to set TCP_KEEPCNT: " + std::string(strerror(errno)));
    }
#endif

    logEvent(DEBUG, "Enabled TCP keepalive (idle=" + std::to_string(idleSeconds) +
                    "s interval=" + std::to_string(intervalSeconds) +
                    "s count=" + std::to_string(probeCount) + ")");
}

void wakeListeningSocket() {
    int fd = listeningSocketFd.load();
    if (fd < 0) {
        return;
    }

    if (::shutdown(fd, SHUT_RDWR) == -1) {
        int err = errno;
        if (err != ENOTCONN && err != EINVAL && err != EBADF) {
            logEvent(WARNING, "Failed to shutdown listening socket: " + std::string(strerror(err)));
        }
    }
}

void requestGracefulShutdown() {
    shutdownRequested.store(true, std::memory_order_relaxed);
    wakeListeningSocket();
}

void trySetRealtimeScheduling(const std::string& threadName, int priority) {
    static std::atomic<bool> warnedOnce{false};
    static std::atomic<bool> successLogged{false};
    struct sched_param param;
    param.sched_priority = priority;

    int rc = pthread_setschedparam(pthread_self(), SCHED_FIFO, &param);
    if (rc == 0) {
        if (!successLogged.exchange(true)) {
            logEvent(INFO, "Applied SCHED_FIFO priority " + std::to_string(priority) + " to " + threadName);
        }
    } else {
        if (rc == EPERM) {
            if (!warnedOnce.exchange(true)) {
                logEvent(WARNING, "Insufficient privileges to apply SCHED_FIFO priority to " + threadName + "."); // needs root or CAP_SYS_NICE
            }
        } else {
            logEvent(WARNING, "Failed to apply SCHED_FIFO priority to " + threadName + ": " + std::strerror(rc));
        }
    }
}

bool isSafeInterfaceName(const std::string& name) {
    if (name.empty() || name.size() >= IFNAMSIZ) {
        return false;
    }
    return std::all_of(name.begin(), name.end(), [](unsigned char c) {
        return std::isalnum(c) != 0 || c == '_' || c == '-' || c == '.';
    });
}

bool isValidCanIdToken(const std::string& id) {
    if (id.empty() || id.size() > 8) {
        return false;
    }
    if (!std::all_of(id.begin(), id.end(), [](unsigned char c) { return std::isxdigit(c) != 0; })) {
        return false;
    }
    try {
        size_t pos = 0;
        unsigned long val = std::stoul(id, &pos, 16);
        return pos == id.size() && val <= CAN_EFF_MASK;
    } catch (...) {
        return false;
    }
}

bool isValidCanPayloadToken(const std::string& payload) {
    if (payload.empty()) {
        return true;
    }
    if ((payload[0] == 'R' || payload[0] == 'r')) {
        if (payload.size() == 1) return true;
        if (payload.size() == 2 && payload[1] >= '0' && payload[1] <= '8') return true;
        return false;
    }
    size_t hexCount = 0;
    for (unsigned char c : payload) {
        if (c == '.' || c == '-') {
            continue;
        }
        if (std::isxdigit(c) == 0) {
            return false;
        }
        ++hexCount;
    }
    return (hexCount % 2 == 0) && hexCount <= 128;
}

bool isSafeCansendCommand(const std::string& command) {
    if (command.find_first_of("\r\n\0;|&$`\\\"'()<>", 0, 15) != std::string::npos) {
        return false;
    }
    size_t sp1 = command.find(' ');
    if (sp1 == std::string::npos) return false;
    size_t sp2 = command.find(' ', sp1 + 1);
    if (sp2 == std::string::npos) return false;
    if (command.find(' ', sp2 + 1) != std::string::npos) return false;

    std::string prog = command.substr(0, sp1);
    std::string iface = command.substr(sp1 + 1, sp2 - sp1 - 1);
    std::string frame = command.substr(sp2 + 1);
    if (prog != "cansend" || !isSafeInterfaceName(iface)) {
        return false;
    }
    size_t hash = frame.find('#');
    if (hash == std::string::npos || frame.find('#', hash + 1) != std::string::npos) {
        return false;
    }
    std::string id = frame.substr(0, hash);
    std::string payload = frame.substr(hash + 1);
    return isValidCanIdToken(id) && isValidCanPayloadToken(payload);
}

// Persistent shell for cansend
struct PersistentShell {
    pid_t pid = -1;
    int stdin_fd = -1;
    int stdout_fd = -1;
    int stderr_fd = -1;
    std::mutex mutex;
    std::atomic<bool> alive{false};
    
    bool start() {
        std::lock_guard<std::mutex> lock(mutex);
        if (alive.load()) return true;
        
        int stdin_pipe[2] = {-1, -1};
        int stdout_pipe[2] = {-1, -1};
        int stderr_pipe[2] = {-1, -1};
        auto closePipes = [&]() {
            for (int fd : {stdin_pipe[0], stdin_pipe[1], stdout_pipe[0], stdout_pipe[1], stderr_pipe[0], stderr_pipe[1]}) {
                if (fd >= 0) close(fd);
            }
        };
        if (pipe2(stdin_pipe, O_CLOEXEC) == -1 ||
            pipe2(stdout_pipe, O_CLOEXEC) == -1 ||
            pipe2(stderr_pipe, O_CLOEXEC) == -1) {
            logEvent(ERROR, "Failed to create pipes for persistent shell: " + std::string(std::strerror(errno)));
            closePipes();
            return false;
        }
        
        pid = fork();
        if (pid == -1) {
            logEvent(ERROR, "Failed to fork persistent shell: " + std::string(std::strerror(errno)));
            closePipes();
            return false;
        }
        
        if (pid == 0) {
            // Child process: shell
            // Ensure shell terminates if parent (server) dies
            prctl(PR_SET_PDEATHSIG, SIGTERM);
            
            close(stdin_pipe[1]);
            close(stdout_pipe[0]);
            close(stderr_pipe[0]);
            
            dup2(stdin_pipe[0], STDIN_FILENO);
            dup2(stdout_pipe[1], STDOUT_FILENO);
            dup2(stderr_pipe[1], STDERR_FILENO);
            
            close(stdin_pipe[0]);
            close(stdout_pipe[1]);
            close(stderr_pipe[1]);
            
            execl("/bin/sh", "sh", nullptr);
            _exit(1);
        }
        
        // Parent process
        close(stdin_pipe[0]);
        close(stdout_pipe[1]);
        close(stderr_pipe[1]);
        
        stdin_fd = stdin_pipe[1];
        stdout_fd = stdout_pipe[0];
        stderr_fd = stderr_pipe[0];
        
        // Set non-blocking for stdout/stderr to avoid deadlocks
        int flags = fcntl(stdout_fd, F_GETFL, 0);
        fcntl(stdout_fd, F_SETFL, flags | O_NONBLOCK);
        flags = fcntl(stderr_fd, F_GETFL, 0);
        fcntl(stderr_fd, F_SETFL, flags | O_NONBLOCK);
        
        alive = true;
        logEvent(INFO, "Started persistent shell with PID " + std::to_string(pid));
        return true;
    }
    
    bool sendCommand(const std::string& command) {
        if (!isSafeCansendCommand(command)) {
            logEvent(ERROR, "Refusing unsafe command for persistent shell: " + command);
            return false;
        }
        std::lock_guard<std::mutex> lock(mutex);
        if (!alive || stdin_fd < 0) {
            return false;
        }
        
        std::string cmd = command + "\n";
        ssize_t written = write(stdin_fd, cmd.c_str(), cmd.size());
        if (written != static_cast<ssize_t>(cmd.size())) {
            logEvent(ERROR, "Failed to write to persistent shell: " + std::string(std::strerror(errno)));
            alive = false;
            return false;
        }
        
        // Add a marker command to know when this command is done
        std::string marker = "echo __DONE__\n";
        written = write(stdin_fd, marker.c_str(), marker.size());
        if (written != static_cast<ssize_t>(marker.size())) {
            logEvent(ERROR, "Failed to write marker to persistent shell");
            alive = false;
            return false;
        }
        
        // Read until we see the marker
        char buffer[4096];
        std::string output;
        auto start = std::chrono::steady_clock::now();
        while (std::chrono::steady_clock::now() - start < std::chrono::milliseconds(100)) {
            ssize_t n = read(stdout_fd, buffer, sizeof(buffer) - 1);
            if (n > 0) {
                buffer[n] = '\0';
                output += buffer;
                if (output.find("__DONE__") != std::string::npos) {
                    return true;
                }
            } else if (n == -1 && errno != EAGAIN && errno != EWOULDBLOCK) {
                logEvent(ERROR, "Error reading from persistent shell: " + std::string(std::strerror(errno)));
                alive = false;
                return false;
            }
            std::this_thread::sleep_for(std::chrono::microseconds(100));
        }
        
        // Timeout - command might have failed
        logEvent(WARNING, "Timeout waiting for persistent shell response");
        return false;
    }
    
    void stop() {
        std::lock_guard<std::mutex> lock(mutex);
        if (!alive) return;
        
        if (stdin_fd >= 0) {
            write(stdin_fd, "exit\n", 5);
            close(stdin_fd);
            stdin_fd = -1;
        }
        if (stdout_fd >= 0) {
            close(stdout_fd);
            stdout_fd = -1;
        }
        if (stderr_fd >= 0) {
            close(stderr_fd);
            stderr_fd = -1;
        }
        
        if (pid > 0) {
            int status;
            kill(pid, SIGTERM);
            waitpid(pid, &status, WNOHANG);
            logEvent(INFO, "Stopped persistent shell with PID " + std::to_string(pid));
            pid = -1;
        }
        
        alive = false;
    }
    
    ~PersistentShell() {
        stop();
    }
};

PersistentShell globalPersistentShell;

bool parseCanFrame(const std::string& frameStr, struct can_frame& frame, std::string& error) {
    auto hashPos = frameStr.find('#');
    if (hashPos == std::string::npos) {
        error = "Missing '#' separator";
        return false;
    }

    std::string idStr = trim(frameStr.substr(0, hashPos));
    std::string dataStr = trim(frameStr.substr(hashPos + 1));

    if (idStr.empty()) {
        error = "Empty CAN ID";
        return false;
    }

    if (idStr.rfind("0x", 0) == 0 || idStr.rfind("0X", 0) == 0) {
        idStr = idStr.substr(2);
    }

    unsigned long canId = 0;
    try {
        size_t pos = 0;
        canId = std::stoul(idStr, &pos, 16);
        if (pos != idStr.size() ||
            !std::all_of(idStr.begin(), idStr.end(), [](unsigned char c) { return std::isxdigit(c) != 0; })) {
            error = "Invalid CAN ID";
            return false;
        }
    } catch (...) {
        error = "Invalid CAN ID";
        return false;
    }

    if (canId > CAN_EFF_MASK) {
        error = "CAN ID out of range";
        return false;
    }

    frame.can_id = static_cast<canid_t>(canId);
    if (canId > CAN_SFF_MASK) {
        frame.can_id |= CAN_EFF_FLAG;
    }

    // Remote frames not supported yet via raw sockets; fall back to cansend in that case
    if (!dataStr.empty() && (dataStr == "R" || dataStr == "r")) {
        error = "RTR frame not supported";
        return false;
    }

    std::string hexData;
    hexData.reserve(dataStr.size());
    for (char c : dataStr) {
        if (std::isspace(static_cast<unsigned char>(c)) || c == '.' || c == '-') {
            continue;
        }
        if (!std::isxdigit(static_cast<unsigned char>(c))) {
            error = "Invalid payload byte";
            return false;
        }
        hexData.push_back(c);
    }

    if (hexData.empty()) {
        frame.can_dlc = 0;
        std::memset(frame.data, 0, sizeof(frame.data));
        return true;
    }

    if (hexData.size() % 2 != 0) {
        error = "Payload must have an even number of hex characters";
        return false;
    }

    auto byteCount = hexData.size() / 2;
    if (byteCount > sizeof(frame.data)) {
        error = "Payload exceeds 8 bytes";
        return false;
    }

    frame.can_dlc = static_cast<__u8>(byteCount);
    for (size_t i = 0; i < byteCount; ++i) {
        std::string byteStr = hexData.substr(i * 2, 2);
        try {
            size_t pos = 0;
            frame.data[i] = static_cast<__u8>(std::stoul(byteStr, &pos, 16));
            if (pos != byteStr.size()) {
                error = "Invalid payload byte";
                return false;
            }
        } catch (...) {
            error = "Invalid payload byte";
            return false;
        }
    }
    return true;
}

bool sendCanFrameRaw(const std::string& interface, const std::string& frameStr, std::string& error) {
    struct can_frame frame{};
    if (!parseCanFrame(frameStr, frame, error)) {
        return false;
    }

    int sock = -1;
    {
        std::lock_guard<std::mutex> lock(globalCanSocketMutex);
        auto it = globalCanSockets.find(interface);
        if (it != globalCanSockets.end()) {
            sock = it->second;
        } else {
            int newSock = socket(PF_CAN, SOCK_RAW | SOCK_CLOEXEC, CAN_RAW);
            if (newSock == -1) {
                error = std::string("socket() failed: ") + std::strerror(errno);
                return false;
            }

            struct ifreq ifr{};
            if (interface.size() >= IFNAMSIZ) {
                close(newSock);
                error = "Interface name too long";
                return false;
            }
            std::strncpy(ifr.ifr_name, interface.c_str(), IFNAMSIZ - 1);
            if (ioctl(newSock, SIOCGIFINDEX, &ifr) == -1) {
                error = std::string("ioctl(SIOCGIFINDEX) failed: ") + std::strerror(errno);
                close(newSock);
                return false;
            }

            struct sockaddr_can addr{};
            addr.can_family = AF_CAN;
            addr.can_ifindex = ifr.ifr_ifindex;
            if (bind(newSock, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) == -1) {
                error = std::string("bind() failed: ") + std::strerror(errno);
                close(newSock);
                return false;
            }

            globalCanSockets.emplace(interface, newSock);
            sock = newSock;
        }
    }

    ssize_t written = write(sock, &frame, sizeof(frame));
    if (written != sizeof(frame)) {
        error = written == -1 ? std::string("write() failed: ") + std::strerror(errno)
                              : "write() wrote partial frame";
        std::lock_guard<std::mutex> lock(globalCanSocketMutex);
        auto it = globalCanSockets.find(interface);
        if (it != globalCanSockets.end() && it->second == sock) {
            close(sock);
            globalCanSockets.erase(it);
        }
        return false;
    }

    return true;
}

// Submit a CAN send request to the dedicated sender thread
bool sendCanViaDedicatedThread(const std::string& canBus,
                               const std::string& canFrame,
                               const std::string& command,
                               const std::string& taskId,
                               const std::shared_ptr<std::atomic<bool>>& activeFlag) {
    auto request = std::make_unique<CanSendRequest>(canBus, canFrame, command, taskId, activeFlag);
    auto future = request->result.get_future();
    bool queueFull = false;

    {
        std::lock_guard<std::mutex> lock(canSendQueueMutex);
        if (!canSenderThreadRunning.load()) {
            return false;
        }
        if (canSendQueue.size() >= MAX_CAN_SEND_QUEUE_SIZE) {
            queueFull = true;
        } else {
            canSendQueue.push(std::move(request));
        }
    }

    if (queueFull) {
        logEvent(WARNING, "CAN send queue full (" + std::to_string(MAX_CAN_SEND_QUEUE_SIZE) + "), dropping frame for task " + taskId);
        return false;
    }

    canSendQueueCV.notify_one();

    // Wait for result
    return future.get();
}

// Dedicated CAN sender thread function
void canSenderThreadFunc() {
    logEvent(INFO, "CAN sender thread started");

    // Set real-time scheduling for this thread if possible
    struct sched_param param;
    param.sched_priority = 50; // Medium-high priority
    int rc = pthread_setschedparam(pthread_self(), SCHED_FIFO, &param);
    if (rc == 0) {
        logEvent(DEBUG, "CAN sender thread set to SCHED_FIFO priority 50");
    } else {
        logEvent(WARNING, "Failed to set real-time scheduling for CAN sender thread: " + std::string(std::strerror(rc)));
    }

    for (;;) {
        std::unique_ptr<CanSendRequest> request;
        bool stopping = false;

        {
            std::unique_lock<std::mutex> lock(canSendQueueMutex);
            canSendQueueCV.wait(lock, [] {
                return !canSendQueue.empty() || !canSenderThreadRunning.load();
            });

            if (!canSenderThreadRunning.load()) {
                stopping = true;
            }

            if (!canSendQueue.empty()) {
                request = std::move(canSendQueue.front());
                canSendQueue.pop();
            } else if (stopping) {
                break;
            }
        }

        if (!request) {
            continue;
        }

        // Fulfill any remaining queued promises with false on shutdown so callers never deadlock
        if (stopping) {
            request->result.set_value(false);
            continue;
        }

        bool success = false;

        // Check global config flag to determine send method
        if (use_raw_can) {
            // Try raw socket first
            std::string error;
            if (sendCanFrameRaw(request->interface, request->frameStr, error)) {
                logEvent(DEBUG, "CAN sender thread: sent frame via raw socket on " + request->interface + ": " + request->frameStr);
                success = true;
            } else {
                logEvent(WARNING, "CAN sender thread: raw send failed on " + request->interface + " for frame " + request->frameStr + ": " + error + ". Falling back to cansend.");
            }
        } else {
            logEvent(DEBUG, "CAN sender thread: USE_RAW_CAN is false, using cansend for " + request->interface + ": " + request->frameStr);
        }

        // Fall back to cansend if raw socket failed or disabled
        if (!success) {
            success = runCansendFallback(request->command, request->taskId, request->activeFlag);
        }

        // Set the result
        request->result.set_value(success);
    }

    logEvent(INFO, "CAN sender thread stopped");
}

bool runCansendFallback(const std::string& command,
                        const std::string& taskId,
                        const std::shared_ptr<std::atomic<bool>>& activeFlag) {
    // If persistent shell is enabled, try it first
    if (use_persistent_shell) {
        if (!globalPersistentShell.alive.load() && !globalPersistentShell.start()) {
            logEvent(WARNING, "Failed to start persistent shell, falling back to vfork");
            // Fall through to vfork method below
        } else {
            logEvent(DEBUG, "Using persistent shell for: " + command);
            bool success = globalPersistentShell.sendCommand(command);
            if (!success) {
                if (activeFlag) {
                    activeFlag->store(false);
                }
                std::string errorMsg = "Persistent shell command failed";
                logEvent(ERROR, "Task " + taskId + " stopped: " + errorMsg);
                std::lock_guard<std::mutex> lock(globalErrorMutex);
                globalTaskErrors[taskId] = errorMsg;
            } else {
                logEvent(DEBUG, "Persistent shell send succeeded");
            }
            return success;
        }
    }
    
    logEvent(DEBUG, "Using vfork/exec for: " + command);
    
    if (!isSafeCansendCommand(command)) {
        if (activeFlag) {
            activeFlag->store(false);
        }
        std::string errorMsg = "Refusing unsafe cansend command";
        logEvent(ERROR, "Task " + taskId + " stopped: " + errorMsg + ": " + command);
        std::lock_guard<std::mutex> lock(globalErrorMutex);
        globalTaskErrors[taskId] = errorMsg;
        return false;
    }

    // Fallback: use vfork/exec per send
    // Parse command to extract cansend arguments
    // Expected format: "cansend <interface> <can_id>#<data>"
    std::istringstream iss(command);
    std::string prog, interface, frame;
    iss >> prog >> interface >> frame;
    
    pid_t pid = vfork();  // vfork is much faster than fork for exec
    if (pid == 0) {
        prctl(PR_SET_PDEATHSIG, SIGTERM);
        // Direct exec without shell — never fall back to /bin/sh -c.
        if (!interface.empty() && !frame.empty()) {
            execl("/usr/bin/cansend", "cansend", interface.c_str(), frame.c_str(), nullptr);
            execlp("cansend", "cansend", interface.c_str(), frame.c_str(), nullptr);
        }
        _exit(127);
    } else if (pid > 0) {
        {
            std::lock_guard<std::mutex> lock(globalPidMutex);
            globalPidToTaskId[pid] = taskId;
        }

        int status;
        bool success = true;
        std::string errorMsg;
        pid_t result = 0;
        
        // Use sigtimedwait for zero-overhead timeout with blocking wait
        // Set up signal mask to block SIGCHLD temporarily
        sigset_t mask, oldmask;
        sigemptyset(&mask);
        sigaddset(&mask, SIGCHLD);
        
        // Block SIGCHLD and save old mask
        pthread_sigmask(SIG_BLOCK, &mask, &oldmask);
        
        // First try non-blocking check in case child already exited
        result = waitpid(pid, &status, WNOHANG);
        
        if (result == 0) {
            // Child still running, wait with timeout
            struct timespec timeout_spec;
            timeout_spec.tv_sec = 5;
            timeout_spec.tv_nsec = 0;
            
            // Wait for SIGCHLD or timeout
            int sig = sigtimedwait(&mask, nullptr, &timeout_spec);
            
            if (sig == SIGCHLD || sig == -1) {
                // Either got SIGCHLD or timeout, try to reap child
                result = waitpid(pid, &status, WNOHANG);
                
                if (result == 0) {
                    // Timeout - child is still running after 5 seconds
                    success = false;
                    errorMsg = "cansend timed out after 5 seconds";
                    logEvent(ERROR, "Task " + taskId + ": " + errorMsg + ", killing PID " + std::to_string(pid));
                    kill(pid, SIGKILL);
                    waitpid(pid, &status, 0); // Clean up zombie
                    result = -2; // Mark as timeout
                }
            }
        }
        
        // Restore original signal mask
        pthread_sigmask(SIG_SETMASK, &oldmask, nullptr);
        
        if (result > 0) {
            if (WIFEXITED(status) && WEXITSTATUS(status) != 0) {
                success = false;
                errorMsg = "cansend failed with exit code " + std::to_string(WEXITSTATUS(status));
            } else if (WIFSIGNALED(status)) {
                success = false;
                errorMsg = "cansend terminated by signal " + std::to_string(WTERMSIG(status));
            }
        } else if (result < 0 && result != -2) {
            success = false;
            errorMsg = "waitpid failed: " + std::string(std::strerror(errno));
        }

        {
            std::lock_guard<std::mutex> lock(globalPidMutex);
            globalPidToTaskId.erase(pid);
        }

        if (!success) {
            if (activeFlag) {
                activeFlag->store(false);
            }
            logEvent(ERROR, "Task " + taskId + " stopped: " + errorMsg);
            std::lock_guard<std::mutex> lock(globalErrorMutex);
            globalTaskErrors[taskId] = errorMsg;
        }

        return success;
    } else {
        std::string errorMsg = std::string("fork() failed: ") + std::strerror(errno);
        logEvent(ERROR, "Task " + taskId + " fallback cansend fork failed: " + errorMsg);
        if (activeFlag) {
            activeFlag->store(false);
        }
        {
            std::lock_guard<std::mutex> lock(globalErrorMutex);
            globalTaskErrors[taskId] = "fork() failed: system resource limit reached";
        }
        return false;
    }
}

/**
 * Fixed worker pool. Higher priority runs first; equal priorities stay FIFO.
 * enqueue_after() parks work on a timer thread until it is due, then moves it
 * onto the worker queue. Worker count is at least 1.
 */
class ThreadPool {
private:
    struct Task {
        int priority;
        std::size_t seq;
        std::function<void()> func;
    };

    struct TaskCmp {
        bool operator()(Task const& a, Task const& b) const {
            if (a.priority != b.priority) return a.priority < b.priority;
            return a.seq > b.seq;
        }
    };

    struct TimedTask {
        std::chrono::steady_clock::time_point runAt;
        int priority;
        std::size_t seq;
        std::function<void()> func;
    };

    struct TimedCmp {
        bool operator()(TimedTask const& a, TimedTask const& b) const {
            if (a.runAt != b.runAt) return a.runAt > b.runAt;
            if (a.priority != b.priority) return a.priority < b.priority;
            return a.seq > b.seq;
        }
    };

public:
    explicit ThreadPool(size_t n = std::thread::hardware_concurrency(),
                        size_t maxQueueSize = MAX_PENDING_POOL_TASKS)
        : stop(false), seq(0), maxPendingTasks(maxQueueSize > 0 ? maxQueueSize : 1) {
        if (n == 0) n = 1;
        for (size_t i = 0; i < n; ++i) {
            threads.emplace_back([this] {
                registry.add(std::this_thread::get_id(), "thread pool worker");
                trySetRealtimeScheduling("thread pool worker", 20);
                for (;;) {
                    Task task;
                    {
                        std::unique_lock<std::mutex> lock(taskMutex);
                        queueCv.wait(lock, [this] { return stop.load() || !taskQueue.empty(); });
                        if (stop.load() && taskQueue.empty()) {
                            break;
                        }
                        task = std::move(taskQueue.top());
                        taskQueue.pop();
                    }
                    queueSpaceCv.notify_one();

                    try {
                        task.func();
                    } catch (...) {
                        // Swallow exceptions so worker loop keeps running
                    }
                }
                registry.remove(std::this_thread::get_id());
            });
        }

        timerThread = std::thread([this] {
            registry.add(std::this_thread::get_id(), "thread pool timer");
            trySetRealtimeScheduling("thread pool timer", 25);
            std::unique_lock<std::mutex> lock(timerMutex);
            while (!stop.load()) {
                if (timedQueue.empty()) {
                    timerCv.wait(lock, [this] { return stop.load() || !timedQueue.empty(); });
                    continue;
                }

                auto nextRun = timedQueue.top().runAt;
                if (stop.load()) {
                    break;
                }

                if (timerCv.wait_until(lock, nextRun, [this, nextRun] {
                        return stop.load() || timedQueue.empty() || timedQueue.top().runAt < nextRun;
                    })) {
                    continue;
                }

                auto now = std::chrono::steady_clock::now();
                if (now < nextRun) {
                    lock.unlock();
                    auto remaining = nextRun - now;
                    struct timespec ts;
                    auto nano = std::chrono::duration_cast<std::chrono::nanoseconds>(remaining);
                    ts.tv_sec = static_cast<time_t>(nano.count() / 1000000000LL);
                    ts.tv_nsec = static_cast<long>(nano.count() % 1000000000LL);
                    struct timespec rem{};
                    int rc;
                    do {
                        rc = clock_nanosleep(CLOCK_MONOTONIC, 0, &ts, &rem);
                        if (rc == EINTR) {
                            ts = rem;
                        }
                    } while (rc == EINTR && !stop.load());
                    lock.lock();
                    if (rc != 0 || stop.load() || timedQueue.empty()) {
                        continue;
                    }
                    if (timedQueue.top().runAt > std::chrono::steady_clock::now()) {
                        continue;
                    }
                }

                TimedTask task = std::move(timedQueue.top());
                timedQueue.pop();
                lock.unlock();
                bool pushed = false;
                {
                    std::unique_lock<std::mutex> queueLock(taskMutex);
                    queueSpaceCv.wait(queueLock, [this] {
                        return stop.load() || taskQueue.size() < maxPendingTasks;
                    });
                    if (!stop.load()) {
                        taskQueue.push(Task{task.priority, task.seq, std::move(task.func)});
                        pushed = true;
                    }
                }
                if (pushed) {
                    queueCv.notify_one();
                }
                lock.lock();
            }
            lock.unlock();
            registry.remove(std::this_thread::get_id());
        });
    }

    template <class F>
    bool enqueue(int priority, F&& f) {
        std::function<void()> fn(std::forward<F>(f));
        {
            std::lock_guard<std::mutex> lock(taskMutex);
            if (stop.load() || taskQueue.size() >= maxPendingTasks) {
                return false;
            }
            taskQueue.push(Task{priority, seq++, std::move(fn)});
        }
        queueCv.notify_one();
        return true;
    }

    template <class Rep, class Period, class F>
    bool enqueue_after(std::chrono::duration<Rep, Period> delay,
                       int priority,
                       F&& f) {
        std::function<void()> fn(std::forward<F>(f));
        auto runAt = std::chrono::steady_clock::now() + std::chrono::duration_cast<std::chrono::steady_clock::duration>(delay);
        TimedTask timedTask{runAt,
                            priority,
                            seq++,
                            std::move(fn)};
        {
            std::lock_guard<std::mutex> lock(timerMutex);
            if (stop.load() || timedQueue.size() >= maxPendingTasks) {
                return false;
            }
            timedQueue.push(std::move(timedTask));
        }
        timerCv.notify_one();
        return true;
    }

    ~ThreadPool() {
        {
            std::lock_guard<std::mutex> tLock(timerMutex);
            std::lock_guard<std::mutex> qLock(taskMutex);
            stop.store(true);
            while (!timedQueue.empty()) {
                timedQueue.pop();
            }
        }
        timerCv.notify_all();
        queueSpaceCv.notify_all();
        queueCv.notify_all();
        if (timerThread.joinable()) {
            timerThread.join();
        }
        for (auto& t : threads) {
            if (t.joinable()) {
                t.join();
            }
        }
    }

private:
    std::vector<std::thread> threads;
    std::priority_queue<Task, std::vector<Task>, TaskCmp> taskQueue;
    std::mutex taskMutex;
    std::condition_variable queueCv;
    std::condition_variable queueSpaceCv;

    std::thread timerThread;
    std::priority_queue<TimedTask, std::vector<TimedTask>, TimedCmp> timedQueue;
    std::mutex timerMutex;
    std::condition_variable timerCv;

    std::atomic<bool> stop;
    std::atomic<std::size_t> seq;
    size_t maxPendingTasks;
};

std::vector<std::string> availableCanInterfaces;
std::mutex canInterfacesMutex;

// helper function to discover CAN interfaces
std::vector<std::string> discoverCanInterfaces() {
    std::vector<std::string> interfaces;
    std::string netPath = "/sys/class/net";
    
    try {
        for (const auto& entry : std::filesystem::directory_iterator(netPath)) {
            if (entry.is_directory()) {
                std::string ifaceName = entry.path().filename().string();
                
                // Method 1: Check for can_bittiming (physical CAN)
                std::string canBittimingPath = entry.path().string() + "/can_bittiming";
                
                // Method 2: Check for type file containing "can" (works for vcan)
                std::string typePath = entry.path().string() + "/type";
                
                // Method 3: Check if interface name starts with "can" or "vcan"
                bool nameMatch = ifaceName.starts_with("can") || ifaceName.starts_with("vcan");
                
                // Method 4: Check /sys/class/net/<iface>/device/net/<iface>
                std::string devicePath = entry.path().string() + "/device";
                
                bool isCanInterface = false;
                std::string detectionMethod;
                
                if (std::filesystem::exists(canBittimingPath)) {
                    isCanInterface = true;
                    detectionMethod = "can_bittiming";
                } else if (std::filesystem::exists(typePath)) {
                    // Read type file
                    std::ifstream typeFile(typePath);
                    int type;
                    if (typeFile >> type) {
                        // ARPHRD_CAN = 280 (0x118)
                        if (type == 280) {
                            isCanInterface = true;
                            detectionMethod = "type=280";
                        }
                    }
                } else if (nameMatch && isSafeInterfaceName(ifaceName)) {
                    // Final fallback: if name matches, check if it exists via ip command
                    std::string checkCmd = "ip link show " + ifaceName + " 2>/dev/null | grep -q 'can\\|vcan'";
                    if (system(checkCmd.c_str()) == 0) {
                        isCanInterface = true;
                        detectionMethod = "ip link";
                    }
                }
                
                if (isCanInterface) {
                    interfaces.push_back(ifaceName);
                    std::string type = ifaceName.starts_with("vcan") ? "virtual" : "physical";
                    logEvent(DEBUG, "Discovered " + type + " CAN interface: " + ifaceName + " (method: " + detectionMethod + ")");
                }
            }
        }
    } catch (const std::exception& e) {
        logEvent(ERROR, "Error discovering CAN interfaces: " + std::string(e.what()));
    }
    
    // Additional fallback: Parse output of 'ip link show type can'
    if (interfaces.empty()) {
        logEvent(DEBUG, "Attempting CAN discovery via 'ip link' command");
        FILE* pipe = popen("ip -o link show 2>/dev/null | grep -E 'can|vcan' | awk '{print $2}' | sed 's/:$//'", "r");
        if (pipe) {
            char buffer[256];
            while (fgets(buffer, sizeof(buffer), pipe) != nullptr) {
                std::string iface = trim(std::string(buffer));
                if (!iface.empty() && std::find(interfaces.begin(), interfaces.end(), iface) == interfaces.end()) {
                    interfaces.push_back(iface);
                    logEvent(DEBUG, "Discovered CAN interface via ip command: " + iface);
                }
            }
            pclose(pipe);
        }
    }
    
    // Sort interfaces for consistent ordering (can0, can1, vcan0, vcan1, etc.)
    std::sort(interfaces.begin(), interfaces.end());
    
    return interfaces;
}

// True when the name was in the last discovery pass.
bool isValidCanInterface(const std::string& interface) {
    std::lock_guard<std::mutex> lock(canInterfacesMutex);
    return std::find(availableCanInterfaces.begin(), 
                     availableCanInterfaces.end(), 
                     interface) != availableCanInterfaces.end();
}

// Per-client task state shared safely between client handler thread and ThreadPool workers
struct ClientSession {
    std::mutex mutex;
    std::unordered_map<std::string, std::shared_ptr<std::atomic<bool>>> taskPauses;  // Paused tasks are kept but don't run
    std::unordered_map<std::string, std::shared_ptr<std::atomic<bool>>> taskActive;  // Active tasks get rescheduled
    std::unordered_map<std::string, std::string> taskDetails;  // Task details for status

    // Counts only active tasks toward maxTasks and prunes inactive records when the map hits maxTasks.
    bool reserveTaskSlot(const std::string& taskId,
                         const std::shared_ptr<std::atomic<bool>>& pauseFlag,
                         const std::shared_ptr<std::atomic<bool>>& activeFlag,
                         const std::string& detail,
                         std::vector<std::string>& prunedIdsOut,
                         size_t maxTasks = MAX_TASKS_PER_CLIENT) {
        std::lock_guard<std::mutex> lock(mutex);
        size_t activeCount = 0;
        for (const auto& [id, flag] : taskActive) {
            if (flag && flag->load()) {
                ++activeCount;
            }
        }
        if (activeCount >= maxTasks) {
            return false;
        }
        if (taskActive.size() >= maxTasks) {
            for (auto it = taskActive.begin(); it != taskActive.end(); ) {
                if (!it->second || !it->second->load()) {
                    prunedIdsOut.push_back(it->first);
                    taskPauses.erase(it->first);
                    taskDetails.erase(it->first);
                    it = taskActive.erase(it);
                } else {
                    ++it;
                }
            }
        }
        taskPauses[taskId] = pauseFlag;
        taskActive[taskId] = activeFlag;
        taskDetails[taskId] = detail;
        return true;
    }
};

#ifndef CANSERVER_NO_MAIN
int main(int argc, char* argv[]) {
    // Save argv for potential exec-based restart
    std::vector<std::string> savedArgs;
    for (int i = 0; i < argc; ++i) savedArgs.emplace_back(argv[i]);
    int sockfd, new_fd;
    struct addrinfo hints, *servinfo, *p;
    struct sockaddr_storage their_addr;
    socklen_t sin_size;
    struct sigaction sa;
    int yes = 1;
    char s[INET6_ADDRSTRLEN];
    int rv;

    int configuredWorkerCount = 1;

    std::memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE;

    if (argc != 2) {
        std::cerr << std::format("Error: incorrect number of arguments. Usage: {} <config_file>\n", *argv);
        logEvent(DEBUG, "server <config_file> has incorrect number of arguments");
        return 1;
    }

    std::string configFileName = argv[1];
    std::optional<std::string> port;

    std::filesystem::path configFilePath(configFileName);
    if (!std::filesystem::is_regular_file(configFilePath)) {
        std::cerr << std::format("Error opening configuration file: {}\n", configFileName);
        logEvent(ERROR, "Error opening configuration file: " + configFileName);
        return 1;
    }

    std::ifstream configFile(configFileName);
    std::string line;
    while (std::getline(configFile, line)) {
        std::string_view lineView(line);
        if (lineView.substr(0, 5) == "PORT=") {
            std::string portStr = trim(std::string(lineView.substr(5)));
            port = portStr;
            logEvent(DEBUG, "Port set to " + *port);
        } else if (lineView.substr(0, 9) == "LOG_PATH=") {
            std::string pathStr = trim(std::string(lineView.substr(9)));
            if (!pathStr.empty()) {
                g_logPath = pathStr;
                logEvent(DEBUG, "Log path set to " + g_logPath);
            }
        } else if (lineView.substr(0, 10) == "LOG_LEVEL=") {
            std::string logLevelStr = trim(std::string(lineView.substr(10)));
            if (auto parsed = parseLogLevel(logLevelStr)) {
                log_level.store(*parsed, std::memory_order_relaxed);
            } else {
                logEvent(WARNING, "Unknown log level '" + logLevelStr + "', using ERROR");
                log_level.store(ERROR, std::memory_order_relaxed);
            }
            logEvent(DEBUG, std::string("Log level set to ") + logLevelToString(log_level.load(std::memory_order_relaxed)));
        }
        else if (lineView.substr(0, 15) == "WORKER_THREADS=") {
            std::string workerThreadsStr = trim(std::string(lineView.substr(15)));
            try {
                int wt = std::stoi(workerThreadsStr);
                if (wt >= 1) {
                    configuredWorkerCount = wt;
                    logEvent(DEBUG, "Worker threads set to " + std::to_string(configuredWorkerCount));
                } else {
                    logEvent(WARNING, "Invalid WORKER_THREADS value '" + workerThreadsStr + "', must be positive integer. Using default.");
                }
            } catch (const std::exception& e) {
                logEvent(WARNING, "Error parsing WORKER_THREADS value '" + workerThreadsStr + "': " + e.what() + ". Using default.");
            }
        }
        else if (lineView.substr(0, 12) == "USE_RAW_CAN=") {
            std::string useRawCanStr = trim(std::string(lineView.substr(12)));
            if (useRawCanStr == "true" || useRawCanStr == "TRUE" || useRawCanStr == "1") {
                use_raw_can = true;
                logEvent(DEBUG, "USE_RAW_CAN set to true (will use raw CAN sockets with fallback to cansend)");
            } else if (useRawCanStr == "false" || useRawCanStr == "FALSE" || useRawCanStr == "0") {
                use_raw_can = false;
                logEvent(DEBUG, "USE_RAW_CAN set to false (will always use cansend)");
            } else {
                logEvent(WARNING, "Invalid USE_RAW_CAN value '" + useRawCanStr + "', using default (true)");
            }
        }
        else if (lineView.substr(0, 21) == "USE_PERSISTENT_SHELL=") {
            std::string usePersistentShellStr = trim(std::string(lineView.substr(21)));
            if (usePersistentShellStr == "true" || usePersistentShellStr == "TRUE" || usePersistentShellStr == "1") {
                use_persistent_shell = true;
                logEvent(DEBUG, "USE_PERSISTENT_SHELL set to true (will use persistent shell for cansend)");
            } else if (usePersistentShellStr == "false" || usePersistentShellStr == "FALSE" || usePersistentShellStr == "0") {
                use_persistent_shell = false;
                logEvent(DEBUG, "USE_PERSISTENT_SHELL set to false (will use vfork/exec per send)");
            } else {
                logEvent(WARNING, "Invalid USE_PERSISTENT_SHELL value '" + usePersistentShellStr + "', using default (false)");
            }
        }
    }
    configFile.close();

    if (!port.has_value()) {
        std::cerr << "Port number not found in configuration file!\n";
        logEvent(ERROR, "Port number not found in configuration file!");
        return 1;
    }

    // Convert port string to int
    try {
        size_t pos = 0;
        int parsedPort = std::stoi(*port, &pos);
        if (pos != port->size() || parsedPort < 1 || parsedPort > 65535) {
            std::cerr << "Invalid port number in configuration file!\n";
            logEvent(ERROR, "Invalid port number in configuration file!");
            return 1;
        }
        ::port = parsedPort;
    } catch (const std::exception& e) {
        std::cerr << "Invalid port number in configuration file!\n";
        logEvent(ERROR, "Invalid port number in configuration file!");
        return 1;
    }

    if ((rv = getaddrinfo(nullptr, std::to_string(::port).c_str(), &hints, &servinfo))!= 0) {
        std::cerr << std::format("getaddrinfo: {}\n", gai_strerror(rv));
        logEvent(ERROR, std::string("getaddrinfo: ") + gai_strerror(rv));
        return 1;
    }

    // Loop through all the results and bind to the first we can
    for (p = servinfo; p!= NULL; p = p->ai_next) {
        if ((sockfd = socket(p->ai_family, p->ai_socktype | SOCK_CLOEXEC, p->ai_protocol)) == -1) {
            std::perror("server: socket");
            logEvent(ERROR, "server: socket");
            continue;
        }

        if (setsockopt(sockfd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(int)) == -1) {
            logEvent(ERROR, "setsockopt");
            throw std::system_error(errno, std::generic_category(), "setsockopt");
        }
        configureTcpKeepalive(sockfd);

        if (bind(sockfd, p->ai_addr, p->ai_addrlen) == -1) {
            close(sockfd);
            std::perror("server: bind");
            logEvent(ERROR, "server: bind");
            continue;
        }

        break;
    }

    freeaddrinfo(servinfo);

    if (p == NULL) {
        std::cerr << "server: failed to bind\n";
        logEvent(ERROR, "server: failed to bind");
        return 2;
    }

    if (listen(sockfd, BACKLOG) == -1) {
        logEvent(ERROR, "server: listen");
        throw std::system_error(errno, std::generic_category(), "listen");
    }

    listeningSocketFd.store(sockfd);

    sa.sa_handler = sigchld_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    if (sigaction(SIGCHLD, &sa, NULL) == -1) {
        logEvent(ERROR, "server: sigaction");
        throw std::system_error(errno, std::generic_category(), "sigaction");
    }

    // Ignore SIGPIPE so server doesn't crash when writing to closed client sockets
    signal(SIGPIPE, SIG_IGN);

    // Install shutdown handlers for SIGINT and SIGTERM so we can clean up child processes
    struct sigaction sa_shutdown{};
    sa_shutdown.sa_handler = shutdown_handler;
    sigemptyset(&sa_shutdown.sa_mask);
    // Don't set SA_RESTART here: we want accept() to be interrupted so we can break out
    sa_shutdown.sa_flags = 0;
    if (sigaction(SIGINT, &sa_shutdown, NULL) == -1) {
        logEvent(WARNING, "server: failed to install SIGINT handler");
    }
    if (sigaction(SIGTERM, &sa_shutdown, NULL) == -1) {
        logEvent(WARNING, "server: failed to install SIGTERM handler");
    }

    logEvent(INFO, "server: waiting for connections...");
    std::cout << "server: waiting for connections...\n";

    // ThreadPool lives on the heap so we can destruct/recreate across restart cycles if needed
    auto make_pool = [&]() {
        return std::make_unique<ThreadPool>(std::max<size_t>(1, std::min<size_t>(configuredWorkerCount, std::thread::hardware_concurrency())));
    };

    std::unique_ptr<ThreadPool> pool = make_pool();

    // Start dedicated CAN sender thread
    canSenderThreadRunning = true;
    std::thread canSenderThread(canSenderThreadFunc);
    const std::thread::id canSenderId = canSenderThread.get_id();
    registry.add(canSenderId, "CAN_SENDER");
    logEvent(INFO, "Started dedicated CAN sender thread");

    // Discover available CAN interfaces
    availableCanInterfaces = discoverCanInterfaces();
    if (availableCanInterfaces.empty()) {
        logEvent(WARNING, "No CAN interfaces found on system");
    } else {
        std::string ifaceList;
        for (const auto& iface : availableCanInterfaces) {
            ifaceList += iface + " ";
        }
        logEvent(INFO, "Available CAN interfaces: " + ifaceList);
    }

    // Tracks each client connection so main() can wake and join all client threads before destroying pool
    struct ActiveClient {
        std::mutex fdMutex;
        int fd;
        std::atomic<bool> finished{false};
        std::thread thread;

        explicit ActiveClient(int clientFd) : fd(clientFd) {}

        void requestStop() {
            std::lock_guard<std::mutex> lock(fdMutex);
            if (fd >= 0) {
                ::shutdown(fd, SHUT_RDWR);
            }
        }

        void closeFd() {
            std::lock_guard<std::mutex> lock(fdMutex);
            if (fd >= 0) {
                ::close(fd);
                fd = -1;
            }
        }
    };

    std::atomic<uint64_t> globalTaskCounter{0};
    std::vector<std::unique_ptr<ActiveClient>> activeClients;
    auto reapFinishedClients = [&]() {
        for (auto it = activeClients.begin(); it != activeClients.end();) {
            if ((*it)->finished.load()) {
                if ((*it)->thread.joinable()) {
                    (*it)->thread.join();
                }
                it = activeClients.erase(it);
            } else {
                ++it;
            }
        }
    };

    while (!shutdownRequested.load() && !restartRequested.load()) {
        reapFinishedClients();

        sin_size = sizeof their_addr;
        new_fd = accept4(sockfd, (struct sockaddr*)&their_addr, &sin_size, SOCK_CLOEXEC);
        if (new_fd == -1) {
            if (shutdownRequested.load() || restartRequested.load()) break;
            if (errno == EINTR) continue;
            logEvent(ERROR, "server: accept");
            std::perror("accept");
            continue;
        }

        reapFinishedClients();
        inet_ntop(their_addr.ss_family, get_in_addr((struct sockaddr*)&their_addr), s, sizeof s);
        std::string clientIp(s);

        if (activeClients.size() >= MAX_CONCURRENT_CLIENTS) {
            logEvent(WARNING, "Rejecting connection from " + clientIp + ": maximum concurrent clients (" + std::to_string(MAX_CONCURRENT_CLIENTS) + ") reached");
            sendAll(new_fd, "ERROR: Server busy, maximum concurrent clients reached\n");
            ::close(new_fd);
            continue;
        }

        configureTcpKeepalive(new_fd);
        std::cout << "Connection from: " << clientIp << std::endl;
        logEvent(INFO, "Connection from: " + clientIp);

        auto client = std::make_unique<ActiveClient>(new_fd);
        ActiveClient* clientPtr = client.get();

        // Create a tracked thread to handle the client communication
        client->thread = std::thread([clientPtr, new_fd, clientIp, &pool, &globalTaskCounter]() {
            struct ClientCleanupGuard {
                ActiveClient* client;
                ~ClientCleanupGuard() {
                    client->closeFd();
                    registry.remove(std::this_thread::get_id());
                    client->finished.store(true);
                }
            } cleanupGuard{clientPtr};

            registry.add(std::this_thread::get_id(), "client handler for " + clientIp);
            std::array<char, MAXDATASIZE> buf;
            ssize_t numbytes;
            bool niceDisconnect = false;
            int priority = 5; // used when a command omits priority
            std::vector<pid_t> clientPids;  // Track PIDs of spawned processes
            auto session = std::make_shared<ClientSession>();
            std::unordered_map<std::string, std::function<void(const std::string& receivedMsg)>> commandMap;

            commandMap["SHUTDOWN"] = [&](const std::string&) {
                logEvent(INFO, "Received SHUTDOWN command from " + clientIp);
                requestGracefulShutdown();
            };

            commandMap["DISCONNECT"] = [&](const std::string&) {
                logEvent(INFO, "Received DISCONNECT command from " + clientIp);
                sendAll(new_fd, "Goodbye\n");
                niceDisconnect = true;
            };

            commandMap["HELP"] = [&](const std::string&) {
                logEvent(INFO, "Received HELP command from " + clientIp);
                std::string helpText = 
                    "=== CAN Server Commands ===\n\n"
                    "CAN Message Commands:\n"
                    "  CANSEND#<id>#<payload>#<interval_ms>#<interface>[#priority]\n"
                    "    Schedule recurring CAN transmit. Examples:\n"
                    "      CANSEND#123#DEADBEEF#1000#vcan0\n"
                    "      CANSEND#0x123#deadbeef#250ms#vcan0#7\n"
                    "    Notes: ID may be hex (0x prefix); time may include 'ms' suffix;\n"
                    "           priority is optional (0-9, default 5)\n\n"
                    "  SEND_TASK#<id>#<payload>#<delay_ms>#<interface>[#priority]\n"
                    "    Schedule single-shot send after delay_ms milliseconds\n\n"
                    "Task Management:\n"
                    "  LIST_TASKS              - List all tasks with status\n"
                    "  PAUSE <task_id>         - Pause a specific task\n"
                    "  RESUME <task_id>        - Resume a paused task\n"
                    "  KILL_TASK <task_id>     - Stop and remove a specific task\n"
                    "  KILL_ALL_TASKS          - Stop and remove all tasks\n\n"
                    "System Information:\n"
                    "  LIST_CAN_INTERFACES     - Show available CAN/vCAN interfaces\n"
                    "  LIST_THREADS            - Show server thread registry\n"
                    "  SET_LOG_LEVEL <level>   - Change log level (DEBUG|INFO|WARNING|ERROR|NOLOG)\n\n"
                    "Server Control:\n"
                    "  SHUTDOWN                - Gracefully shutdown the server\n"
                    "  RESTART                 - Restart the server\n"
                    "  DISCONNECT              - Disconnect from server\n"
                    "  HELP                    - Show this help message\n\n";
                sendAll(new_fd, helpText);
            };

            commandMap["notice me senpai"] = [&](const std::string&) {
                logEvent(INFO, "Received 'notice me senpai' from " + clientIp);
                sendAll(new_fd, "Senpai noticed you! (^_^) Here's a cookie: *crunch*\n");
            };

            commandMap["LIST_THREADS"] = [&](const std::string&) {
                logEvent(INFO, "Received LIST_THREADS command from " + clientIp);
                const std::string threadsStr = registry.toString();
                sendAll(new_fd, threadsStr);
            };

            commandMap["RESTART"] = [&](const std::string&) {
                logEvent(INFO, "Received RESTART command from " + clientIp);
                sendAll(new_fd, "Server restarting...\n");
                restartRequested.store(true);
                requestGracefulShutdown();
            };

            commandMap["KILL_THREAD "] = [&](const std::string& msg) {
                std::string threadIdStr = trim(msg.substr(12));
                try {
                    std::thread::id threadId = std::thread::id(std::stoull(threadIdStr));
                    registry.remove(threadId);
                    logEvent(INFO, "Removed thread " + threadIdStr + " as per request from " + clientIp);
                    sendAll(new_fd, "Thread removed\n");
                } catch (const std::exception& e) {
                    logEvent(ERROR, "Invalid thread ID in KILL_THREAD command from " + clientIp);
                    sendAll(new_fd, "Invalid thread ID\n");
                }
            };

            commandMap["SET_LOG_LEVEL "] = [&](const std::string& msg) {
                std::string levelStr = trim(msg.substr(14));
                auto parsed = parseLogLevel(levelStr);
                if (!parsed) {
                    logEvent(ERROR, "Invalid log level in SET_LOG_LEVEL command from " + clientIp);
                    sendAll(new_fd, "Invalid log level\n");
                    return;
                }
                log_level.store(*parsed, std::memory_order_relaxed);
                const std::string normalized(logLevelToString(*parsed));
                logEvent(INFO, "Log level set to " + normalized + " as per request from " + clientIp);
                const std::string resp = "Log level set to " + normalized + "\n";
                sendAll(new_fd, resp);
            };

            commandMap["PAUSE "] = [&](const std::string& msg) {
                std::string taskId = trim(msg.substr(6));
                bool found = false;
                {
                    std::lock_guard<std::mutex> lock(session->mutex);
                    auto it = session->taskPauses.find(taskId);
                    if (it != session->taskPauses.end() && it->second) {
                        it->second->store(true);
                        found = true;
                    }
                }
                if (found) {
                    std::string resp = "Paused " + taskId + "\n";
                    sendAll(new_fd, resp);
                } else {
                    sendAll(new_fd, "Task not found\n");
                }
            };

            commandMap["RESUME "] = [&](const std::string& msg) {
                std::string taskId = trim(msg.substr(7));
                bool found = false;
                {
                    std::lock_guard<std::mutex> lock(session->mutex);
                    auto it = session->taskPauses.find(taskId);
                    if (it != session->taskPauses.end() && it->second) {
                        it->second->store(false);
                        found = true;
                    }
                }
                if (found) {
                    std::string resp = "Resumed " + taskId + "\n";
                    sendAll(new_fd, resp);
                } else {
                    sendAll(new_fd, "Task not found\n");
                }
            };

            commandMap["LIST_TASKS"] = [&](const std::string&) {
                struct TaskSnapshot {
                    std::string id;
                    std::string detail;
                    bool active;
                    bool paused;
                };
                std::vector<TaskSnapshot> snapshot;
                {
                    std::lock_guard<std::mutex> lock(session->mutex);
                    snapshot.reserve(session->taskDetails.size());
                    for (const auto& [id, detail] : session->taskDetails) {
                        auto actIt = session->taskActive.find(id);
                        auto pauseIt = session->taskPauses.find(id);
                        bool isActive = (actIt != session->taskActive.end() && actIt->second) ? actIt->second->load() : false;
                        bool isPaused = (pauseIt != session->taskPauses.end() && pauseIt->second) ? pauseIt->second->load() : false;
                        snapshot.push_back(TaskSnapshot{id, detail, isActive, isPaused});
                    }
                }

                std::string response = "Active tasks:\n";
                for (const auto& item : snapshot) {
                    std::string status;
                    std::string errMsg;
                    if (!item.active) {
                        std::lock_guard<std::mutex> lock(globalErrorMutex);
                        auto errIt = globalTaskErrors.find(item.id);
                        if (errIt != globalTaskErrors.end()) {
                            status = "stopped (error)";
                            errMsg = errIt->second;
                        } else {
                            status = "stopped";
                        }
                    } else if (item.paused) {
                        status = "paused";
                    } else {
                        status = "running";
                    }
                    response += item.id + ": " + item.detail + " (" + status + ")\n";
                    if (!errMsg.empty()) {
                        response += "  Error: " + errMsg + "\n";
                    }
                }
                sendAll(new_fd, response);
            };

            commandMap["KILL_TASK "] = [&](const std::string& msg) {
                std::string taskId = trim(msg.substr(10));  // "KILL_TASK " is 10 chars
                bool found = false;
                {
                    std::lock_guard<std::mutex> lock(session->mutex);
                    auto it = session->taskActive.find(taskId);
                    if (it != session->taskActive.end()) {
                        if (it->second) {
                            it->second->store(false);  // Stop rescheduling
                        }
                        session->taskPauses.erase(taskId);
                        session->taskDetails.erase(taskId);
                        session->taskActive.erase(it);
                        found = true;
                    }
                }
                if (found) {
                    {
                        std::lock_guard<std::mutex> lock(globalErrorMutex);
                        globalTaskErrors.erase(taskId);  // Clean up error message
                    }
                    logEvent(INFO, "Killed task " + taskId + " from " + clientIp);
                    std::string resp = "Task " + taskId + " killed\n";
                    sendAll(new_fd, resp);
                } else {
                    sendAll(new_fd, "Task not found\n");
                }
            };

            commandMap["KILL_ALL_TASKS"] = [&](const std::string&) {
                logEvent(INFO, "Received KILL_ALL_TASKS command from " + clientIp);
                std::vector<std::string> killedIds;
                {
                    std::lock_guard<std::mutex> lock(session->mutex);
                    killedIds.reserve(session->taskActive.size());
                    for (auto& [id, active] : session->taskActive) {
                        if (active) {
                            active->store(false);  // Stop all rescheduling
                        }
                        killedIds.push_back(id);
                    }
                    session->taskPauses.clear();
                    session->taskDetails.clear();
                    session->taskActive.clear();
                }
                {
                    std::lock_guard<std::mutex> lock(globalErrorMutex);
                    for (const auto& id : killedIds) {
                        globalTaskErrors.erase(id);
                    }
                }
                sendAll(new_fd, "All tasks killed\n");
            };

            commandMap["LIST_CAN_INTERFACES"] = [&](const std::string&) {
                logEvent(INFO, "Received LIST_CAN_INTERFACES command from " + clientIp);
                std::string response;
                {
                    std::lock_guard<std::mutex> lock(canInterfacesMutex);
                    // Refresh interfaces before listing to ensure current state
                    availableCanInterfaces = discoverCanInterfaces();
                    
                    if (availableCanInterfaces.empty()) {
                        response = "No CAN interfaces available\n";
                    } else {
                        response = "Available CAN interfaces (" + 
                                  std::to_string(availableCanInterfaces.size()) + "):\n";
                        for (const auto& iface : availableCanInterfaces) {
                            response += "  " + iface + "\n";
                        }
                    }
                }
                sendAll(new_fd, response);
            };

            auto setupRecurringCansend = [&](const std::string& canBus,
                                             const std::string& canFrame,
                                             const std::string& commandString,
                                             int intervalMs,
                                             int priority,
                                             ThreadPool& targetPool,
                                             const std::shared_ptr<ClientSession>& clientSession,
                                             std::string& errorOut) -> std::string {
                std::string taskId = "task_" + std::to_string(globalTaskCounter.fetch_add(1));
                auto pauseFlag = std::make_shared<std::atomic<bool>>(false);
                auto activeFlag = std::make_shared<std::atomic<bool>>(true);

                std::vector<std::string> prunedIds;
                if (!clientSession->reserveTaskSlot(
                        taskId,
                        pauseFlag,
                        activeFlag,
                        commandString + " every " + std::to_string(intervalMs) + "ms priority " + std::to_string(priority),
                        prunedIds)) {
                    errorOut = "ERROR: Maximum tasks per client (" + std::to_string(MAX_TASKS_PER_CLIENT) + ") reached\n";
                    return "";
                }
                if (!prunedIds.empty()) {
                    std::lock_guard<std::mutex> errLock(globalErrorMutex);
                    for (const auto& id : prunedIds) {
                        globalTaskErrors.erase(id);
                    }
                }

                // Use weak_ptr inside the callback to avoid a shared_ptr reference cycle
                auto recurring = std::make_shared<std::function<void()>>();
                std::weak_ptr<std::function<void()>> weakRecurring = recurring;
                std::string busCopy = canBus;
                std::string frameCopy = canFrame;
                std::string commandCopy = commandString;
                int interval = intervalMs;

                auto enqueueRecurring = [&targetPool, interval, priority](std::shared_ptr<std::function<void()>> fn) -> bool {
                    return targetPool.enqueue_after(std::chrono::milliseconds(interval),
                                                    priority,
                                                    [fn = std::move(fn)]() {
                                                        try {
                                                            (*fn)();
                                                        } catch (...) {
                                                            logEvent(ERROR, "Unhandled exception in recurring cansend task");
                                                        }
                                                    });
                };

                *recurring = [weakRecurring,
                              busCopy,
                              frameCopy,
                              commandCopy,
                              taskId,
                              pauseFlag,
                              activeFlag,
                              enqueueRecurring]() mutable {
                    if (!activeFlag->load()) return;

                    if (!pauseFlag->load()) {
                        sendCanViaDedicatedThread(busCopy, frameCopy, commandCopy, taskId, activeFlag);
                    }

                    if (activeFlag->load()) {
                        if (auto self = weakRecurring.lock()) {
                            if (!enqueueRecurring(std::move(self))) {
                                activeFlag->store(false);
                                logEvent(WARNING, "Stopped recurring task " + taskId + ": scheduler queue full or stopping");
                            }
                        }
                    }
                };

                if (!enqueueRecurring(std::move(recurring))) {
                    activeFlag->store(false);
                    std::lock_guard<std::mutex> lock(clientSession->mutex);
                    clientSession->taskPauses.erase(taskId);
                    clientSession->taskActive.erase(taskId);
                    clientSession->taskDetails.erase(taskId);
                    errorOut = "ERROR: Server task queue is full\n";
                    return "";
                }
                return taskId;
            };

            auto setupSingleShotCansend = [&](const std::string& canBus,
                                              const std::string& canFrame,
                                              const std::string& commandString,
                                              int delayMs,
                                              int priority,
                                              ThreadPool& targetPool,
                                              const std::shared_ptr<ClientSession>& clientSession,
                                              std::string& errorOut) -> std::string {
                std::string taskId = "task_" + std::to_string(globalTaskCounter.fetch_add(1));
                auto pauseFlag = std::make_shared<std::atomic<bool>>(false);
                auto activeFlag = std::make_shared<std::atomic<bool>>(true);

                std::vector<std::string> prunedIds;
                if (!clientSession->reserveTaskSlot(
                        taskId,
                        pauseFlag,
                        activeFlag,
                        commandString + " once after " + std::to_string(delayMs) + "ms priority " + std::to_string(priority),
                        prunedIds)) {
                    errorOut = "ERROR: Maximum tasks per client (" + std::to_string(MAX_TASKS_PER_CLIENT) + ") reached\n";
                    return "";
                }
                if (!prunedIds.empty()) {
                    std::lock_guard<std::mutex> errLock(globalErrorMutex);
                    for (const auto& id : prunedIds) {
                        globalTaskErrors.erase(id);
                    }
                }

                // Use weak_ptr inside the callback to avoid a shared_ptr reference cycle
                auto singleShot = std::make_shared<std::function<void()>>();
                std::weak_ptr<std::function<void()>> weakSingleShot = singleShot;
                *singleShot = [weakSingleShot,
                               canBus,
                               canFrame,
                               commandString,
                               taskId,
                               pauseFlag,
                               activeFlag,
                               priority,
                               &targetPool,
                               clientSession]() mutable {
                    if (!activeFlag->load()) {
                        return;
                    }

                    if (pauseFlag->load()) {
                        if (auto self = weakSingleShot.lock()) {
                            if (!targetPool.enqueue_after(std::chrono::milliseconds(50),
                                                          priority,
                                                          [self = std::move(self)]() {
                                                              (*self)();
                                                          })) {
                                activeFlag->store(false);
                                logEvent(WARNING, "Stopped paused single-shot task " + taskId + ": scheduler queue full or stopping");
                            }
                        }
                        return;
                    }

                    bool success = sendCanViaDedicatedThread(canBus, canFrame, commandString, taskId, activeFlag);
                    {
                        std::lock_guard<std::mutex> lock(clientSession->mutex);
                        activeFlag->store(false);
                        auto it = clientSession->taskDetails.find(taskId);
                        if (it != clientSession->taskDetails.end()) {
                            it->second = success
                                ? (commandString + " once (completed)")
                                : (commandString + " once (error)");
                        }
                    }
                };

                if (!targetPool.enqueue_after(std::chrono::milliseconds(delayMs),
                                              priority,
                                              [singleShot = std::move(singleShot)]() {
                                                  (*singleShot)();
                                              })) {
                    activeFlag->store(false);
                    std::lock_guard<std::mutex> lock(clientSession->mutex);
                    clientSession->taskPauses.erase(taskId);
                    clientSession->taskActive.erase(taskId);
                    clientSession->taskDetails.erase(taskId);
                    errorOut = "ERROR: Server task queue is full\n";
                    return "";
                }

                return taskId;
            };

            struct CansendConfig {
                std::string command;
                std::string canIdData;
                std::string canBus;
                int intervalMs;
                int priority;
            };

            auto parseCansendPayload = [&](const std::string& payload,
                                            int defaultPriority,
                                            int minIntervalMs,
                                            CansendConfig& outConfig,
                                            std::string& errorMsg) -> bool {
                std::vector<std::string> parts;
                std::stringstream ss(payload);
                std::string part;
                while (std::getline(ss, part, '#')) {
                    parts.push_back(trim(part));
                }

                if (parts.size() < 4) {
                    errorMsg = "ERROR: Invalid CANSEND syntax. Usage: CANSEND#<id>#<payload>#<time_ms>#<bus> [priority 0-9]\n";
                    return false;
                }

                std::string canId = parts[0];
                std::string canPayload = parts[1];
                std::string timeStr = parts[2];
                std::string canBus = parts[3];

                if (canId.starts_with("0x") || canId.starts_with("0X")) {
                    canId = canId.substr(2);
                }

                if (timeStr.ends_with("ms")) {
                    timeStr = timeStr.substr(0, timeStr.size() - 2);
                }

                int parsedPriority = defaultPriority;
                if (parts.size() >= 5 && !parts[4].empty()) {
                    std::string priorityStr = trim(parts[4]);
                    if (priorityStr.size() == 1 && priorityStr[0] >= '0' && priorityStr[0] <= '9') {
                        parsedPriority = priorityStr[0] - '0';
                    }
                }

                if (!isValidCanIdToken(canId)) {
                    errorMsg = "ERROR: Invalid CAN ID '" + canId + "'. Expected 1-8 hex digits (<= 1FFFFFFF).\n";
                    return false;
                }

                if (!isValidCanPayloadToken(canPayload)) {
                    errorMsg = "ERROR: Invalid CAN payload '" + canPayload + "'. Expected even hex bytes or R[0-8].\n";
                    return false;
                }

                if (!isValidCanInterface(canBus)) {
                    errorMsg = "ERROR: CAN interface '" + canBus + "' is not available. Use LIST_CAN_INTERFACES to see available interfaces.\n";
                    return false;
                }

                int intervalMs;
                try {
                    size_t pos = 0;
                    intervalMs = std::stoi(timeStr, &pos);
                    if (pos != timeStr.size()) {
                        errorMsg = "ERROR: Invalid time value\n";
                        return false;
                    }
                } catch (...) {
                    errorMsg = "ERROR: Invalid time value\n";
                    return false;
                }

                if (intervalMs < 0) {
                    errorMsg = "ERROR: Time value must be non-negative\n";
                    return false;
                }

                if (intervalMs < minIntervalMs) {
                    errorMsg = "ERROR: Recurring interval must be at least " + std::to_string(minIntervalMs) + "ms\n";
                    return false;
                }

                std::string canIdData = canId + "#" + canPayload;
                outConfig.command = "cansend " + canBus + " " + canIdData;
                outConfig.canIdData = canIdData;
                outConfig.canBus = canBus;
                outConfig.intervalMs = intervalMs;
                outConfig.priority = parsedPriority;
                return true;
            };

            while (!niceDisconnect && !shutdownRequested.load()) {
                numbytes = recv(new_fd, buf.data(), MAXDATASIZE - 1, 0);
                if (numbytes == -1) {
                    if (errno == EINTR && !shutdownRequested.load()) {
                        continue;
                    }
                    if (!shutdownRequested.load()) {
                        logEvent(ERROR, "recv failed for " + clientIp + ": " + std::strerror(errno));
                    }
                    break;
                } else if (numbytes == 0) {
                    logEvent(INFO, "Client disconnected: " + clientIp);
                    break;
                }

                buf[numbytes] = '\0';
                std::string receivedMsg(buf.data(), static_cast<size_t>(numbytes));
                logEvent(DEBUG, "Received from " + clientIp + ": " + receivedMsg);

                bool handled = false;
                for (const auto& pair : commandMap) {
                    if (receivedMsg.rfind(pair.first, 0) == 0) {
                        pair.second(receivedMsg);
                        handled = true;
                        break;
                    }
                }
                if (!handled) {
                    if (receivedMsg.rfind("SEND_TASK#", 0) == 0) {
                        std::string payload = trim(receivedMsg.substr(10));
                        CansendConfig cfg;
                        std::string errorMsg;
                        if (!parseCansendPayload(payload, priority, 0, cfg, errorMsg)) {
                            logEvent(ERROR, "Invalid SEND_TASK payload from " + clientIp + ": " + payload);
                            sendAll(new_fd, errorMsg);
                            continue;
                        }

                        logEvent(INFO, "Parsed SEND_TASK: " + cfg.canBus + " " + cfg.canIdData + " in " + std::to_string(cfg.intervalMs) + "ms priority " + std::to_string(cfg.priority) + " from " + clientIp);
                        std::string scheduleErr;
                        std::string taskId = setupSingleShotCansend(cfg.canBus,
                                                                    cfg.canIdData,
                                                                    cfg.command,
                                                                    cfg.intervalMs,
                                                                    cfg.priority,
                                                                    *pool,
                                                                    session,
                                                                    scheduleErr);
                        if (taskId.empty()) {
                            logEvent(WARNING, "Failed to schedule SEND_TASK from " + clientIp + ": " + scheduleErr);
                            sendAll(new_fd, scheduleErr);
                            continue;
                        }
                        std::string response = "OK: SEND_TASK scheduled with task ID: " + taskId + "\n";
                        sendAll(new_fd, response);
                    } else if (receivedMsg.rfind("CANSEND#", 0) == 0) {
                        std::string payload = trim(receivedMsg.substr(8));
                        CansendConfig cfg;
                        std::string errorMsg;
                        if (!parseCansendPayload(payload, priority, MIN_RECURRING_INTERVAL_MS, cfg, errorMsg)) {
                            logEvent(ERROR, "Invalid CANSEND payload from " + clientIp + ": " + payload);
                            sendAll(new_fd, errorMsg);
                            continue;
                        }

                        logEvent(INFO, "Parsed CANSEND: " + cfg.canBus + " " + cfg.canIdData + " every " + std::to_string(cfg.intervalMs) + "ms priority " + std::to_string(cfg.priority) + " from " + clientIp);
                        std::string scheduleErr;
                        std::string taskId = setupRecurringCansend(cfg.canBus,
                                                                   cfg.canIdData,
                                                                   cfg.command,
                                                                   cfg.intervalMs,
                                                                   cfg.priority,
                                                                   *pool,
                                                                   session,
                                                                   scheduleErr);
                        if (taskId.empty()) {
                            logEvent(WARNING, "Failed to schedule CANSEND from " + clientIp + ": " + scheduleErr);
                            sendAll(new_fd, scheduleErr);
                            continue;
                        }
                        std::string response = "OK: CANSEND scheduled with task ID: " + taskId + "\n";
                        sendAll(new_fd, response);
                    } else {
                        logEvent(WARNING, "Unknown command from " + clientIp + ": " + receivedMsg);
                        std::string response = "Unknown command: " + receivedMsg;
                        sendAll(new_fd, response);
                    }
                }
            }

            // Clean up all tasks on disconnect
            logEvent(INFO, "Cleaning up tasks for disconnected client: " + clientIp);
            std::vector<std::string> clientTaskIds;
            {
                std::lock_guard<std::mutex> lock(session->mutex);
                clientTaskIds.reserve(session->taskActive.size());
                for (auto& [id, active] : session->taskActive) {
                    if (active) {
                        active->store(false);  // Stop all task rescheduling
                    }
                    clientTaskIds.push_back(id);
                    logEvent(DEBUG, "Stopped task " + id + " for client " + clientIp);
                }
                session->taskPauses.clear();
                session->taskDetails.clear();
                session->taskActive.clear();
            }
            {
                std::lock_guard<std::mutex> lock(globalErrorMutex);
                for (const auto& id : clientTaskIds) {
                    if (globalTaskErrors.erase(id) > 0) {
                        logEvent(DEBUG, "Cleaned up error for task " + id);
                    }
                }
            }

            // Clean up any remaining PIDs on disconnect
            for (auto pid : clientPids) {
                kill(pid, SIGTERM);
                {
                    std::lock_guard<std::mutex> lock(globalPidMutex);
                    globalPidToTaskId.erase(pid);
                }
            }
            clientPids.clear();
        });

        activeClients.push_back(std::move(client));
    }
    // Begin shutdown sequence
    logEvent(INFO, "Server shutdown requested, performing cleanup");

    // Close the listening socket to stop accepting new connections
    close(sockfd);
    listeningSocketFd.store(-1);

    // Wake and join all client threads before destroying ThreadPool
    logEvent(INFO, "Stopping and joining active client threads");
    for (auto& client : activeClients) {
        client->requestStop();
    }
    for (auto& client : activeClients) {
        if (client->thread.joinable()) {
            client->thread.join();
        }
    }
    activeClients.clear();

    // Destroy ThreadPool before stopping CAN sender thread so in-flight worker tasks can complete
    logEvent(INFO, "Stopping thread pool");
    pool.reset();

    // Stop the CAN sender thread
    logEvent(INFO, "Stopping CAN sender thread");
    {
        std::lock_guard<std::mutex> lock(canSendQueueMutex);
        canSenderThreadRunning.store(false);
    }
    canSendQueueCV.notify_all();
    if (canSenderThread.joinable()) {
        canSenderThread.join();
    }
    registry.remove(canSenderId);
    logEvent(INFO, "CAN sender thread stopped");

    // Stop persistent shell if running
    if (use_persistent_shell || globalPersistentShell.alive.load()) {
        logEvent(INFO, "Stopping persistent shell");
        globalPersistentShell.stop();
    }

    // Best-effort: terminate any remaining child processes we tracked
    {
        std::lock_guard<std::mutex> lock(globalPidMutex);
        for (const auto& [pid, tid] : globalPidToTaskId) {
            if (pid <= 0) continue;
            if (kill(pid, SIGTERM) == 0) {
                logEvent(INFO, std::string("Sent SIGTERM to child pid ") + std::to_string(pid) + " (task " + tid + ")");
            } else {
                logEvent(WARNING, std::string("Failed to kill child pid ") + std::to_string(pid) + ": " + std::string(strerror(errno)));
            }
        }
        globalPidToTaskId.clear();
    }

    // Close cached CAN raw sockets before exiting or execv-restarting so no FDs leak
    closeAllCanSockets();

    logEvent(INFO, "Server exit complete.");
    // If a restart was requested by a client, execv the same binary with the same args
    if (restartRequested.load()) {
        logEvent(INFO, "Restart requested — execv'ing self");
        std::vector<char*> execArgs;
        for (auto &s : savedArgs) execArgs.push_back(const_cast<char*>(s.c_str()));
        execArgs.push_back(nullptr);
        execv(execArgs[0], execArgs.data());
        // If execv returns, log and fall through to exit
        logEvent(ERROR, "execv failed: " + std::string(strerror(errno)));
    }

    return 0;
}
#endif // CANSERVER_NO_MAIN
