// thread_main.cpp
// @see https://github.com/DelegateMQ/DelegateMQ
// Main entry point for the DelegateMQ Thread Monitor Console TUI application.

#define NOMINMAX

#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/screen.hpp>
#include <ftxui/component/component.hpp>
#include <ftxui/component/screen_interactive.hpp>

#include "UdpSocket.h"
#include "delegate-mq/extras/databus/NodePackets.h"
#include "DmqFrame.h"
#include "delegate-mq/extras/util/ThreadMonitorSer.h"
#include "delegate-mq/extras/util/NetworkConnect.h"

#include <iostream>
#include <vector>
#include <map>
#include <string>
#include <thread>
#include <mutex>
#include <atomic>
#include <chrono>
#include <sstream>
#include <algorithm>
#include <iomanip>
#include <cstdlib>

using namespace ftxui;

struct ThreadRecord {
    dmq::util::ThreadStatsPacket packet;
    std::chrono::steady_clock::time_point lastSeen;
    std::string ip;
};

// Global state
static std::map<std::string, ThreadRecord> g_threads;
static std::mutex g_threadsMutex;
static std::atomic<bool> g_running{true};
static std::atomic<uint32_t> g_packetCount{0};
static std::string g_statusMessage = "Waiting for thread stats...";

// Unique key: IP + CPU + Thread
static std::string MakeKey(const dmq::util::ThreadStatsPacket& p, const std::string& ip) {
    return ip + ":" + p.cpu_name + ":" + p.thread_name;
}

static void ReceiverThread(UdpSocket& socket) {
    socket.SetReceiveTimeout(100);
    std::vector<uint8_t> buffer(16384);
    dmq::util::ThreadStatsPacketSerializer serializer;

    while (g_running) {
        int received = socket.Receive(buffer.data(), (int)buffer.size());
        if (received > 0) {
            std::string senderIp = socket.GetRemoteAddress();
            g_packetCount++;

            // One DelegateMQ message per datagram (NodeReporter); keep only thread statistics
            uint16_t id = 0;
            dmq::ByteReader iss;
            if (!UnframeDmq(buffer.data(), static_cast<size_t>(received), id, iss) ||
                id != dmq::databus::THREAD_STATS_REMOTE_ID) {
                continue;
            }

            dmq::util::ThreadStatsPacket packet;
            serializer.Read(iss, packet);

            if (!packet.thread_name.empty()) {
                std::string key = MakeKey(packet, senderIp);
                std::lock_guard<std::mutex> lock(g_threadsMutex);
                ThreadRecord& rec = g_threads[key];
                rec.packet = std::move(packet);
                rec.lastSeen = std::chrono::steady_clock::now();
                rec.ip = senderIp;
            }
        }
    }
}

/// A stack value in bytes, or "n/a" when the sender's port doesn't track it
/// (desktop threads, or an RTOS build without the kernel's stack tracking)
static std::string StackValue(uint32_t bytes) {
    return bytes == dmq::STACK_UNKNOWN ? std::string("n/a") : std::to_string(bytes);
}

/// Peak stack used in bytes (size - least free), or STACK_UNKNOWN if either is unknown
static uint32_t StackUsed(const dmq::util::ThreadStatsPacket& p) {
    if (p.stack_free_min == dmq::STACK_UNKNOWN || p.stack_size == dmq::STACK_UNKNOWN)
        return dmq::STACK_UNKNOWN;
    return p.stack_size >= p.stack_free_min ? (p.stack_size - p.stack_free_min) : 0u;
}

/// "peak used / size" for the Stack column; "n/a" when neither is known
static std::string StackText(const dmq::util::ThreadStatsPacket& p) {
    if (p.stack_free_min == dmq::STACK_UNKNOWN && p.stack_size == dmq::STACK_UNKNOWN)
        return "n/a";
    return StackValue(StackUsed(p)) + "/" + StackValue(p.stack_size);
}

/// Least free stack as a fraction of the size; negative when either is unknown
static double StackFreeFraction(const dmq::util::ThreadStatsPacket& p) {
    if (p.stack_free_min == dmq::STACK_UNKNOWN || p.stack_size == dmq::STACK_UNKNOWN || p.stack_size == 0)
        return -1.0;
    return static_cast<double>(p.stack_free_min) / static_cast<double>(p.stack_size);
}

/// --once: every thread heard from, as plain text, sorted by CPU then thread.
static void PrintThreadTable() {
    std::vector<ThreadRecord> records;
    {
        std::lock_guard<std::mutex> lock(g_threadsMutex);
        for (auto& pair : g_threads) records.push_back(pair.second);
    }
    std::sort(records.begin(), records.end(), [](const ThreadRecord& a, const ThreadRecord& b) {
        if (a.packet.cpu_name != b.packet.cpu_name) return a.packet.cpu_name < b.packet.cpu_name;
        return a.packet.thread_name < b.packet.thread_name;
    });

    std::cout << std::left << std::setw(12) << "CPU" << std::setw(26) << "Thread" << std::setw(16) << "IP"
              << std::right << std::setw(6) << "QCur" << std::setw(6) << "QWin" << std::setw(6) << "QMax"
              << std::setw(10) << "LatAvg" << std::setw(10) << "LatMax" << std::setw(10) << "InvAvg"
              << std::setw(10) << "InvMax" << std::setw(10) << "Dispatch"
              << std::setw(11) << "StackUsed" << std::setw(11) << "StackSize" << "\n";
    for (const auto& r : records) {
        const auto& p = r.packet;
        std::cout << std::left << std::setw(12) << (std::string)p.cpu_name << std::setw(26) << (std::string)p.thread_name
                  << std::setw(16) << r.ip << std::right << std::setw(6) << p.queue_depth
                  << std::setw(6) << p.queue_depth_max_window << std::setw(6) << p.queue_depth_max_all
                  << std::fixed << std::setprecision(2)
                  << std::setw(10) << p.latency_avg_ms << std::setw(10) << p.latency_max_all_ms
                  << std::setw(10) << p.invoke_avg_ms << std::setw(10) << p.invoke_max_all_ms
                  << std::setw(10) << p.dispatch_count
                  << std::setw(11) << StackValue(StackUsed(p)) << std::setw(11) << StackValue(p.stack_size) << "\n";
    }
    std::cout << records.size() << " thread(s), " << g_packetCount.load() << " packet(s) received" << std::endl;
}

int main(int argc, char* argv[]) {
    uint16_t port = 9998; // Default DataBus UDP port
    int onceSeconds = 0;
    std::string multicastGroup;
    std::string localInterface;

    // Argument parsing
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--multicast" && i + 1 < argc) {
            multicastGroup = argv[++i];
        } else if (arg == "--interface" && i + 1 < argc) {
            localInterface = argv[++i];
        } else if (arg == "--once" && i + 1 < argc) {
            onceSeconds = (std::max)(1, std::atoi(argv[++i]));
        } else if (std::isdigit(arg[0])) {
            port = (uint16_t)std::stoi(arg);
        } else {
            std::cerr << "Unknown argument: " << arg << std::endl;
            std::cout << "Usage: dmq-thread [port] [--multicast <group_addr>] [--interface <addr>] [--once <sec>]" << std::endl;
            std::cout << "  --once <sec>: Listen for <sec> seconds, print the thread table as plain text, and exit" << std::endl;
            return 1;
        }
    }

    dmq::util::NetworkContext winsock;
    // Open the socket before the UI starts, so a failure (e.g. another tool
    // already on the port) is reported plainly instead of an empty display.
    UdpSocket socket;
    std::string err = socket.Listen(port, multicastGroup, localInterface);
    if (!err.empty()) {
        std::cerr << err << std::endl;
        return 1;
    }

    std::thread receiver(ReceiverThread, std::ref(socket));

    // --- Non-interactive: collect, print the table once, exit ---
    if (onceSeconds > 0) {
        std::this_thread::sleep_for(std::chrono::seconds(onceSeconds));
        g_running = false;
        receiver.join();
        PrintThreadTable();
        return 0;
    }

    auto screen = ScreenInteractive::Fullscreen();

    auto renderer = Renderer([&] {
        std::vector<ThreadRecord> records;
        {
            std::lock_guard<std::mutex> lock(g_threadsMutex);
            for (auto& pair : g_threads) records.push_back(pair.second);
        }

        // Sort by CPU then Thread
        std::sort(records.begin(), records.end(), [](const ThreadRecord& a, const ThreadRecord& b) {
            if (a.packet.cpu_name != b.packet.cpu_name) return a.packet.cpu_name < b.packet.cpu_name;
            return a.packet.thread_name < b.packet.thread_name;
        });

        // Column widths: the whole row fits a 140-column console
        constexpr int W_CPU = 10, W_THREAD = 25, W_IP = 16, W_Q = 5, W_MS = 8, W_STACK = 12;

        Elements rows;
        // Header
        rows.push_back(hbox({
            text(" CPU")    | bold | size(WIDTH, EQUAL, W_CPU),
            separator(),
            text(" Thread") | bold | size(WIDTH, EQUAL, W_THREAD),
            separator(),
            text(" IP")     | bold | size(WIDTH, EQUAL, W_IP),
            separator(),
            text(" QCur")   | bold | size(WIDTH, EQUAL, W_Q),
            separator(),
            text(" QWin")   | bold | size(WIDTH, EQUAL, W_Q),
            separator(),
            text(" QMax")   | bold | size(WIDTH, EQUAL, W_Q),
            separator(),
            text(" LAvg")   | bold | size(WIDTH, EQUAL, W_MS),
            separator(),
            text(" LWin")   | bold | size(WIDTH, EQUAL, W_MS),
            separator(),
            text(" LMax")   | bold | size(WIDTH, EQUAL, W_MS),
            separator(),
            text(" IAvg")   | bold | size(WIDTH, EQUAL, W_MS),
            separator(),
            text(" IWin")   | bold | size(WIDTH, EQUAL, W_MS),
            separator(),
            text(" IMax")   | bold | size(WIDTH, EQUAL, W_MS),
            separator(),
            text(" Stack")  | bold | size(WIDTH, EQUAL, W_STACK),
            }) | color(Color::White));
            rows.push_back(separator());

            auto fmtFloat = [](float f) {
                std::stringstream ss;
                ss << std::fixed << std::setprecision(2) << f;
                return ss.str();
            };

            for (const auto& rec : records) {
            auto& p = rec.packet;

            rows.push_back(hbox({
                text(" " + p.cpu_name)    | size(WIDTH, EQUAL, W_CPU),
                separator(),
                text(" " + p.thread_name) | size(WIDTH, EQUAL, W_THREAD),
                separator(),
                text(" " + rec.ip)        | size(WIDTH, EQUAL, W_IP),
                separator(),
                text(" " + std::to_string(p.queue_depth)) | size(WIDTH, EQUAL, W_Q),
                separator(),
                text(" " + std::to_string(p.queue_depth_max_window)) | size(WIDTH, EQUAL, W_Q),
                separator(),
                text(" " + std::to_string(p.queue_depth_max_all)) | size(WIDTH, EQUAL, W_Q),
                separator(),
                text(" " + fmtFloat(p.latency_avg_ms)) | size(WIDTH, EQUAL, W_MS),
                separator(),
                text(" " + fmtFloat(p.latency_max_window_ms)) | size(WIDTH, EQUAL, W_MS),
                separator(),
                text(" " + fmtFloat(p.latency_max_all_ms)) | size(WIDTH, EQUAL, W_MS),
                separator(),
                text(" " + fmtFloat(p.invoke_avg_ms)) | size(WIDTH, EQUAL, W_MS),
                separator(),
                text(" " + fmtFloat(p.invoke_max_window_ms)) | size(WIDTH, EQUAL, W_MS),
                separator(),
                text(" " + fmtFloat(p.invoke_max_all_ms)) | size(WIDTH, EQUAL, W_MS),
                separator(),
                // Little stack left at its worst: yellow under 25% free, red under 10%
                [&] {
                    auto cell = text(" " + StackText(p)) | size(WIDTH, EQUAL, W_STACK);
                    const double free = StackFreeFraction(p);
                    if (free >= 0.0 && free < 0.10) return cell | color(Color::Red) | bold;
                    if (free >= 0.0 && free < 0.25) return cell | color(Color::Yellow);
                    return cell;
                }(),
            }));
            }
        return vbox({
            text("DelegateMQ Thread Monitor") | bold | color(Color::Cyan) | center,
            text(" Packets: " + std::to_string(g_packetCount)) | dim,
            text(" Q: queue depth (now, this window, max). L: wait in queue, I: run time, in ms (average, "
                 "this window's max, all-time max). Stack: peak used / size, bytes") | dim,
            vbox(std::move(rows)) | border,
        });
    });

    auto component = CatchEvent(renderer, [&](Event event) {
        if (event == Event::Character('q')) {
            screen.Exit();
            return true;
        }
        return false;
    });

    std::thread refresher([&] {
        while (g_running) {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            screen.PostEvent(Event::Custom);
        }
    });

    screen.Loop(component);
    g_running = false;
    receiver.join();
    refresher.join();

    return 0;
}
