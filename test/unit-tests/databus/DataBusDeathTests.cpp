// Death tests: calls that must fault (DMQ_ASSERT_TRUE ends the process), run
// in a child process. The suite re-runs this executable once per case with
// DMQ_DEATH_TEST=<case> set; test/main.cpp hands that to
// RunDataBusDeathCase() before anything else starts. The child's fault hook
// checks the fault came from the expected header and exits with
// DEATH_EXPECTED_FAULT, before the fault handler's stack traces and abort().

#include "delegate-mq/DelegateMQ.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <cctype>
#include <chrono>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#if defined(DMQ_DATABUS) && defined(DMQ_HAS_THREADING) && (defined(_WIN32) || defined(__linux__))

#include "delegate-mq/extras/databus/NetworkNode.h"
#include "delegate-mq/extras/databus/LinkNode.h"
#include "delegate-mq/extras/databus/ServiceLink.h"
#include "delegate-mq/port/transport/shm-ring/ShmRingTransport.h"
#include "delegate-mq/extras/rpc/RemoteDispatcher.h"

#if defined(_WIN32)
    #include "delegate-mq/port/transport/win32-udp/Win32UdpTransport.h"
    using DeathUdpTransport = dmq::transport::Win32UdpTransport;
    #include <stdlib.h>
    #include <windows.h>
#else
    #include "delegate-mq/port/transport/linux-udp/LinuxUdpTransport.h"
    using DeathUdpTransport = dmq::transport::LinuxUdpTransport;
    #include <cerrno>
    #include <csignal>
    #include <spawn.h>
    #include <sys/wait.h>
    #include <unistd.h>
    extern char** environ;
#endif

using namespace dmq;
using namespace dmq::databus;

namespace {

constexpr int DEATH_EXPECTED_FAULT = 77;   // faulted in the expected header
constexpr int DEATH_OTHER_FAULT = 78;      // faulted somewhere else
constexpr int DEATH_NO_FAULT = 79;         // the call returned
constexpr int DEATH_UNKNOWN_CASE = 80;
constexpr int CHILD_EXEC_FAILED = -127;    // this executable can't be re-run here
constexpr int CHILD_TIMED_OUT = -2;        // killed: blocked instead of faulting
constexpr auto CHILD_TIMEOUT = std::chrono::seconds(30);

using DeathShm = dmq::transport::ShmRingTransport<32, 128>;
constexpr DelegateRemoteId RESERVED_ACK = 0;        // ACK_REMOTE_ID
constexpr DelegateRemoteId RESERVED_HIGH = 0xFFFE;  // the library's diagnostics range

serialization::serializer::Serializer<void(int)> g_ser;

// For the RemoteDispatcher cases: sends nothing, receives nothing
class IdleTransport : public dmq::transport::ITransport {
public:
    int Send(const dmq::ByteWriter&, const dmq::transport::DmqHeader&) override { return 0; }
    int Receive(dmq::ByteReader& is, dmq::transport::DmqHeader&) override {
        is.assign(nullptr, 0);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        return RECEIVE_NO_DATA;
    }
};

struct BindTarget { void On(int) {} };

struct DeathCase {
    const char* name;
    const char* faultFile;   // the fault must come from this header
    void (*run)();
};

const DeathCase s_cases[] = {
    // Issue #58: a null participant was dereferenced (a crash, not a fault)
    { "DataBusAddParticipantNull", "DataBus.h", [] {
        DataBus::AddParticipant(nullptr);
    } },
    { "NetworkNodeSendReserved", "NetworkNode.h", [] {
        NetworkNode<DeathUdpTransport> node;
        node.Send<int>("death/nn", RESERVED_ACK, g_ser);
    } },
    { "NetworkNodeReceiveReserved", "NetworkNode.h", [] {
        NetworkNode<DeathUdpTransport> node;
        node.Receive<int>("death/nn", RESERVED_HIGH, g_ser);
    } },
    { "LinkNodeSendReserved", "LinkNode.h", [] {
        LinkNode<DeathShm> link;
        link.Send<int>("death/ln", RESERVED_HIGH, g_ser);
    } },
    { "LinkNodeReceiveReserved", "LinkNode.h", [] {
        LinkNode<DeathShm> link;
        link.Receive<int>("death/ln", RESERVED_ACK, g_ser);
    } },
    { "ServiceLinkAddServiceReserved", "ServiceLink.h", [] {
        DeathShm transport;
        Participant participant(transport);
        ServiceLink link(participant, transport);
        link.AddService<int, int>(RESERVED_HIGH, g_ser, g_ser);
    } },
    // Issue #75: RegisterEndpoint() accepted null, reserved and duplicate ids
    { "RemoteDispatcherRegisterNull", "RemoteDispatcher.cpp", [] {
        dmq::rpc::RemoteDispatcher dispatcher;
        dispatcher.RegisterEndpoint(5, nullptr);
    } },
    { "RemoteDispatcherRegisterReserved", "RemoteDispatcher.cpp", [] {
        IdleTransport transport;
        dmq::rpc::RemoteDispatcher dispatcher;
        RemoteChannel<void(int)> channel(transport, g_ser);
        dispatcher.RegisterEndpoint(RESERVED_ACK, channel);
    } },
    { "RemoteDispatcherRegisterDuplicate", "RemoteDispatcher.cpp", [] {
        IdleTransport transport;
        dmq::rpc::RemoteDispatcher dispatcher;
        RemoteChannel<void(int)> a(transport, g_ser);
        RemoteChannel<void(int)> b(transport, g_ser);
        dispatcher.RegisterEndpoint(5, a);
        dispatcher.RegisterEndpoint(5, b);
    } },
    // Single use: Start() after Stop() silently didn't restart
    { "RemoteDispatcherStartAfterStop", "RemoteDispatcher.cpp", [] {
        IdleTransport transport;
        dmq::rpc::RemoteDispatcher dispatcher;
        dispatcher.Attach(transport, transport);
        dispatcher.Start();
        dispatcher.Stop();
        dispatcher.Start();
    } },
    // Stop() on the network thread did half the job and returned
    { "RemoteDispatcherStopOnNetworkThread", "RemoteDispatcher.cpp", [] {
        IdleTransport transport;
        dmq::rpc::RemoteDispatcher dispatcher;
        dispatcher.Attach(transport, transport);
        dispatcher.Start();
        dmq::MakeDelegate(&dispatcher, &dmq::rpc::RemoteDispatcher::Stop, dispatcher.GetThread(), dmq::WAIT_INFINITE)();
    } },
    // A null target was called through on the first received message
    { "RemoteChannelBindNull", "RemoteChannel.h", [] {
        IdleTransport transport;
        RemoteChannel<void(int)> channel(transport, g_ser);
        channel.Bind(static_cast<BindTarget*>(nullptr), &BindTarget::On, 5);
    } },
};

const char* g_expectedFile = nullptr;

void OnDeathFault(const char* file, unsigned short) {
    const bool expected = file && g_expectedFile && std::strstr(file, g_expectedFile) != nullptr;
    std::_Exit(expected ? DEATH_EXPECTED_FAULT : DEATH_OTHER_FAULT);
}

void SilenceOutput() {
#if defined(_WIN32)
    const char* nul = "NUL";
#else
    const char* nul = "/dev/null";
#endif
    (void)std::freopen(nul, "w", stdout);
    (void)std::freopen(nul, "w", stderr);
}

std::string SelfPath() {
#if defined(_WIN32)
    char path[MAX_PATH] = {};
    const DWORD n = GetModuleFileNameA(nullptr, path, MAX_PATH);
    return (n > 0 && n < MAX_PATH) ? std::string(path, n) : std::string();
#else
    char path[4096] = {};
    const ssize_t n = readlink("/proc/self/exe", path, sizeof(path) - 1);
    return n > 0 ? std::string(path, static_cast<size_t>(n)) : std::string();
#endif
}

// This process's environment with DMQ_DEATH_TEST=name, built in the parent:
// the environment itself isn't changed, so other threads can't see it change
std::vector<std::string> ChildEnvironment(const char* name) {
#if defined(_WIN32)
    char** env = _environ;
#else
    char** env = environ;
#endif
    // DMQ_TEST is dropped too: the child runs only its death case
    std::vector<std::string> out;
    for (char** e = env; e && *e; ++e)
        if (std::strncmp(*e, "DMQ_DEATH_TEST=", 15) != 0 && std::strncmp(*e, "DMQ_TEST=", 9) != 0)
            out.emplace_back(*e);
    out.emplace_back(std::string("DMQ_DEATH_TEST=") + name);
#if defined(_WIN32)
    // CreateProcess documents the block as sorted by name, case-insensitively
    std::sort(out.begin(), out.end(), [](const std::string& a, const std::string& b) {
        return std::lexicographical_compare(a.begin(), a.end(), b.begin(), b.end(),
            [](char x, char y) { return std::toupper(static_cast<unsigned char>(x)) < std::toupper(static_cast<unsigned char>(y)); });
    });
#endif
    return out;
}

// Runs this executable with DMQ_DEATH_TEST=name. Returns its exit code,
// CHILD_EXEC_FAILED, CHILD_TIMED_OUT, or -1 on another error.
int RunChild(const std::string& self, const char* name) {
    const std::vector<std::string> envStrings = ChildEnvironment(name);

#if defined(_WIN32)
    // An environment block: each "NAME=value" ends in a NUL, the block in another
    std::string block;
    for (const auto& e : envStrings) {
        block += e;
        block.push_back('\0');
    }
    block.push_back('\0');
    std::string commandLine = "\"" + self + "\"";
    STARTUPINFOA si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessA(self.c_str(), &commandLine[0], nullptr, nullptr, FALSE, 0,
                        &block[0], nullptr, &si, &pi))
        // Only "this can't run here" skips; any other failure fails the case
        return GetLastError() == ERROR_BAD_EXE_FORMAT ? CHILD_EXEC_FAILED : -1;
    CloseHandle(pi.hThread);
    HANDLE process = pi.hProcess;
    const DWORD timeoutMs = static_cast<DWORD>(std::chrono::duration_cast<std::chrono::milliseconds>(CHILD_TIMEOUT).count());
    if (WaitForSingleObject(process, timeoutMs) != WAIT_OBJECT_0) {
        TerminateProcess(process, 1);
        WaitForSingleObject(process, INFINITE);
        CloseHandle(process);
        return CHILD_TIMED_OUT;
    }
    DWORD code = 0;
    const BOOL ok = GetExitCodeProcess(process, &code);
    CloseHandle(process);
    return ok ? static_cast<int>(code) : -1;
#else
    std::vector<char*> envp;
    for (const auto& e : envStrings)
        envp.push_back(const_cast<char*>(e.c_str()));
    envp.push_back(nullptr);
    char* argv[] = { const_cast<char*>(self.c_str()), nullptr };
    // posix_spawn, not fork(): the parent has threads, and a forked child may
    // only call async-signal-safe functions before exec
    pid_t pid = 0;
    const int spawnError = posix_spawn(&pid, self.c_str(), nullptr, nullptr, argv, envp.data());
    if (spawnError != 0)
        // Only "this can't run here" (QEMU user mode, no binfmt_misc) skips;
        // ENOMEM, EAGAIN and the rest fail the case
        return spawnError == ENOEXEC ? CHILD_EXEC_FAILED : -1;
    const auto deadline = std::chrono::steady_clock::now() + CHILD_TIMEOUT;
    int status = 0;
    for (;;) {
        const pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid)
            break;
        if (r < 0 && errno != EINTR)
            return -1;
        if (std::chrono::steady_clock::now() >= deadline) {
            kill(pid, SIGKILL);
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
            return CHILD_TIMED_OUT;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (!WIFEXITED(status))
        return -1;
    // An exec failure inside posix_spawn (older C libraries) exits 127
    return WEXITSTATUS(status) == 127 ? CHILD_EXEC_FAILED : WEXITSTATUS(status);
#endif
}

} // namespace

// The child: runs the case, which must fault. Never returns.
void RunDataBusDeathCase(const char* name) {
    SilenceOutput();
    for (const auto& c : s_cases) {
        if (std::strcmp(name, c.name) == 0) {
            g_expectedFile = c.faultFile;
            dmq::util::SetFaultHook(&OnDeathFault);
            c.run();
            std::_Exit(DEATH_NO_FAULT);
        }
    }
    std::_Exit(DEATH_UNKNOWN_CASE);
}

int DataBusDeathTestMain() {
    std::cout << "Starting DataBusDeathTest..." << std::endl;
    const std::string self = SelfPath();
    DMQ_ASSERT_TRUE(!self.empty());
    for (const auto& c : s_cases) {
        const int code = RunChild(self, c.name);
        if (code == CHILD_EXEC_FAILED) {
            // e.g. a cross build run under QEMU user mode, which can't exec
            // a foreign binary without binfmt_misc. No case exits 127.
            std::cout << "DataBusDeathTest skipped: can't re-run this executable here" << std::endl;
            return 0;
        }
        if (code != DEATH_EXPECTED_FAULT)
            std::cout << "  " << c.name << ": exit code " << code
                      << " (expected " << DEATH_EXPECTED_FAULT << ")" << std::endl;
        DMQ_ASSERT_TRUE(code == DEATH_EXPECTED_FAULT);
    }
    std::cout << "DataBusDeathTest PASSED!" << std::endl;
    return 0;
}

#else

void RunDataBusDeathCase(const char*) { std::_Exit(80); }
int DataBusDeathTestMain() { return 0; }

#endif
