// main.cpp
// DataBus Shapes Demo Client (Subscriber).
//
// Receives shape positions via Multicast and renders them in a TUI using FTXUI.
// DeadlineSubscription monitors the Square topic — if no data arrives within
// 1 second the status line turns red; it recovers automatically when data resumes.
// Shapes are handled on their own thread (ShapeRx); built with DMQ_DATABUS_TOOLS,
// ThreadMonitor reports that thread's queue depth and wait times to dmq-thread.

#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/screen.hpp>
#include <ftxui/component/component.hpp>
#include <ftxui/component/screen_interactive.hpp>
#include <ftxui/dom/canvas.hpp>

#include "delegate-mq/DelegateMQ.h"
#include "SystemMessages.h"
#include "SystemIds.h"
#include <iostream>
#include <memory>
#include <vector>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <string>
#include <map>
#include <atomic>

#include "delegate-mq/extras/util/NetworkConnect.h"

#ifdef DMQ_DATABUS_TOOLS
#include "NodeBridge.h"
#include "delegate-mq/extras/util/ThreadMonitor.h"
#endif

using namespace ftxui;

// State shared between DataBus callbacks and the UI thread.
struct GlobalState {
    std::mutex mutex;
    std::map<std::string, ShapeMsg> shapes;
    std::atomic<bool> serverOnline{false};
    std::atomic<int> busErrors{0};
    ScreenInteractive* screen = nullptr;
} g_state;

// Holds all network and DataBus infrastructure for the client.
struct ClientState {
    dmq::transport::MulticastTransport transport;
    std::shared_ptr<dmq::databus::Participant> group;
    dmq::serialization::Serializer<void(ShapeMsg)> serializer;
};

// Create the multicast SUB transport.
static bool SetupTransport(ClientState& s, const std::string& localIP) {
    if (s.transport.Create(dmq::transport::MulticastTransport::Type::SUB, "239.1.1.1", 8000, localIP.c_str()) != 0) {
        std::cerr << "Failed to create Multicast transport" << std::endl;
        return false;
    }
    // Short receive timeout: the net thread also runs Timer::ProcessTimers() for
    // the deadline, so a long blocking Receive() would report "Server Offline" late.
    s.transport.SetRecvTimeout(std::chrono::milliseconds(5));
    return true;
}

// Register incoming multicast topics so they flow through the local DataBus.
// Subscribers and DeadlineSubscriptions are set up in main() after this call.
static void SetupDataBus(ClientState& s) {
    s.group = std::make_shared<dmq::databus::Participant>(s.transport);
    dmq::databus::DataBus::AddIncomingTopic<ShapeMsg>(SystemTopic::Square,   SystemTopic::SquareId,   *s.group, s.serializer);
    dmq::databus::DataBus::AddIncomingTopic<ShapeMsg>(SystemTopic::Circle,   SystemTopic::CircleId,   *s.group, s.serializer);
    dmq::databus::DataBus::AddIncomingTopic<ShapeMsg>(SystemTopic::Triangle, SystemTopic::TriangleId, *s.group, s.serializer);
}

int main(int argc, char* argv[]) {
    int duration = 0;
    if (argc > 1) duration = atoi(argv[1]);

#ifdef _WIN32
    dmq::util::NetworkContext winsock;
#endif
    std::string localIP = dmq::util::NetworkContext::GetLocalAddress();

#ifdef DMQ_DATABUS_TOOLS
    NodeBridge::StartMulticast("ShapesClient", "239.1.1.1", 9998, localIP);
#endif

    ClientState s;
    if (!SetupTransport(s, localIP)) return -1;

    auto screen = ScreenInteractive::Fullscreen();
    g_state.screen = &screen;

    SetupDataBus(s);

    // Shapes are handled on their own thread rather than the network receive
    // thread, which then only receives (see "Receive handlers" in
    // docs/APP-GUIDE.md). DROP: if the UI falls behind, skip stale positions.
    dmq::os::Thread shapeThread("ShapeRx", 100, dmq::FullPolicy::DROP,
                                dmq::DEFAULT_DISPATCH_TIMEOUT, "ShapesClient");
    shapeThread.CreateThread();
#ifdef DMQ_DATABUS_TOOLS
    // Publish ShapeRx's stats every 2 s; NodeBridge sends them to dmq-thread.
    dmq::util::ThreadMonitor::Register(&shapeThread);
    dmq::util::ThreadMonitor::Enable();
#endif

    // Subscribe to each shape topic: update render state and mark server online.
    auto onShape = [](const char* topic, const ShapeMsg& msg) {
        {
            std::lock_guard<std::mutex> lock(g_state.mutex);
            g_state.shapes[topic] = msg;
        }
        g_state.serverOnline = true;
        if (g_state.screen)
            g_state.screen->PostEvent(Event::Custom);
    };

    auto connSquare   = dmq::databus::DataBus::Subscribe<ShapeMsg>(SystemTopic::Square,
        [onShape](const ShapeMsg& m) { onShape(SystemTopic::Square,   m); }, &shapeThread);
    auto connCircle   = dmq::databus::DataBus::Subscribe<ShapeMsg>(SystemTopic::Circle,
        [onShape](const ShapeMsg& m) { onShape(SystemTopic::Circle,   m); }, &shapeThread);
    auto connTriangle = dmq::databus::DataBus::Subscribe<ShapeMsg>(SystemTopic::Triangle,
        [onShape](const ShapeMsg& m) { onShape(SystemTopic::Triangle, m); }, &shapeThread);

    // Bus errors (a failed deserialize or a type mismatch) are counted and shown
    // in the status line; printing would scribble over the full-screen UI.
    auto connError = dmq::databus::DataBus::SubscribeError([](const dmq::xstring&, dmq::DelegateError) {
        g_state.busErrors++;
        if (g_state.screen)
            g_state.screen->PostEvent(Event::Custom);
    });

    // Deadline monitoring: if Square stops arriving for more than 1 second,
    // mark the server offline and force a UI redraw. Recovers automatically
    // when deliveries resume — no extra wiring needed.
    auto onServerSilent = []() {
        g_state.serverOnline = false;
        if (g_state.screen)
            g_state.screen->PostEvent(Event::Custom);
    };

    dmq::databus::DeadlineSubscription<ShapeMsg> deadlineSquare{
        SystemTopic::Square,
        std::chrono::milliseconds(1000),
        dmq::MakeDelegate([](const ShapeMsg&) {}),  // data handled by connSquare above
        dmq::MakeDelegate(onServerSilent)
    };

    // Background thread: receive multicast data and drive the deadline timer.
    std::atomic<bool> running{true};
    std::thread netThread([&]() {
        while (running) {
            s.group->ProcessIncoming();
            dmq::util::Timer::ProcessTimers();  // drives DeadlineSubscription timer
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    });

    // FTXUI render loop
    auto renderer = Renderer([&] {
        auto c = Canvas(200, 100);

        bool online = g_state.serverOnline.load();

        {
            std::lock_guard<std::mutex> lock(g_state.mutex);
            for (auto const& [topic, shape] : g_state.shapes) {
                if (topic == SystemTopic::Square) {
                    for (int x = 0; x < 10; ++x)
                        for (int y = 0; y < 10; ++y)
                            c.DrawBlock(shape.x * 2 + x, shape.y * 2 + y, true, Color::Blue);
                } else if (topic == SystemTopic::Circle) {
                    c.DrawBlockCircle(shape.x * 2, shape.y * 2, 10, Color::Red);
                }
            }
        }

        auto statusText = online
            ? text("  \u25cf  Server Online  ") | color(Color::Green) | bold
            : text("  \u25cf  Server Offline \u2014 no data for >1s  ") | color(Color::Red) | bold;

        const int busErrors = g_state.busErrors.load();
        auto errorText = busErrors > 0
            ? text("  Bus errors: " + std::to_string(busErrors) + "  ") | color(Color::Red)
            : text("");

        return vbox({
            text("DelegateMQ DataBus - Multicast Shapes Demo") | bold | color(Color::Green) | center,
            text("Interface: " + localIP + " | Group: 239.1.1.1:8000") | dim | center,
            hbox({ filler(), statusText, errorText, filler() }),
            separator(),
            canvas(std::move(c)) | flex | border,
            hbox({
                filler(),
                text("Data-Driven Rendering | 'q' or Ctrl+C to quit") | dim,
                filler()
            })
        });
    });

    auto component = CatchEvent(renderer, [&](Event event) {
        if (event == Event::Character('q') || event == Event::Character('\x03')) {
            screen.Exit();
            return true;
        }
        return false;
    });

    // Optional run time: a joinable timer thread that ends the UI loop. If the
    // user quits first, the stop flag wakes it and it is joined before `screen`
    // goes out of scope, so it never calls Exit() on a destroyed screen.
    std::mutex durationMutex;
    std::condition_variable durationCv;
    bool durationStop = false;
    std::thread durationThread;
    if (duration > 0) {
        durationThread = std::thread([&]() {
            std::unique_lock<std::mutex> lock(durationMutex);
            if (!durationCv.wait_for(lock, std::chrono::seconds(duration), [&] { return durationStop; }))
                screen.Exit();
        });
    }

    screen.Loop(component);

    if (durationThread.joinable()) {
        {
            std::lock_guard<std::mutex> lock(durationMutex);
            durationStop = true;
        }
        durationCv.notify_one();
        durationThread.join();
    }

    running = false;
    netThread.join();
    s.transport.Close();

#ifdef DMQ_DATABUS_TOOLS
    dmq::util::ThreadMonitor::Disable();
    dmq::util::ThreadMonitor::Deregister(&shapeThread);
    NodeBridge::Stop();
#endif
    shapeThread.ExitThread();

    std::cout << "\r" << std::flush;

    return 0;
}
