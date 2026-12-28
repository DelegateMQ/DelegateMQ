/// @file
/// @brief Implement the reactor pattern using a delegate to store and 
/// invoke the event handlers.

#include "Reactor.h"
#include "delegate-mq/DelegateMQ.h"
#include <iostream>
#include <map>
#include <vector>
#include <functional>
#include <chrono>
#include <thread>
#include <mutex>
#include <condition_variable>

using namespace dmq;
using namespace dmq::os;
using namespace dmq::util;
using namespace std;

namespace Example
{
    // Event types
    enum class EventType {
        Timer,
        IORead,
        IOWrite
    };

    // Base class for event handlers
    class EventHandler {
    public:
        virtual ~EventHandler() = default;
        virtual void handleEvent() = 0;
    };

    // TimerEventHandler: Simulates a timeout event handler
    class TimerEventHandler : public EventHandler {
    public: 
        void handleEvent() override {
            std::cout << "Timer event triggered!" << std::endl;
        }
    };

    // IOReadEventHandler: Simulates a read event handler
    class IOReadEventHandler : public EventHandler {
    public:
        void handleEvent() override {
            std::cout << "Read event triggered!" << std::endl;
        }
    };

    // IOWriteEventHandler: Simulates a write event handler
    class IOWriteEventHandler : public EventHandler {
    public:
        void handleEvent() override {
            std::cout << "Write event triggered!" << std::endl;
        }
    };

    // Reactor class to manage event handling
    class Reactor {
    public:
        using EventHandlerPtr = std::shared_ptr<EventHandler>;

        void registerEvent(EventType eventType, EventHandlerPtr handler) {
            std::lock_guard<std::mutex> lock(mutex_);
            eventHandlers_[eventType] = MakeDelegate(handler, &EventHandler::handleEvent);
        }

        void deregisterEvent(EventType eventType) {
            std::lock_guard<std::mutex> lock(mutex_);
            eventHandlers_.erase(eventType);
        }

        void dispatchEvents() {
            // Simulate a simple event dispatch loop
            while (true) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));  // Wait for events

                // For demonstration, just call each handler in the event map.
                // Copy them under the lock and call them outside it, so a handler
                // can register or deregister events without deadlocking.
                std::vector<DelegateMemberSp<EventHandler, void(void)>> handlers;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    for (auto& [eventType, handler] : eventHandlers_)
                        handlers.push_back(handler);
                }
                for (auto& handler : handlers) {
                    handler();  // Trigger the event handler
                }

                // Exit the loop after some number of iterations (to avoid an infinite loop in this example)
                if (++count_ >= 3) break;
            }
        }

    private:
        std::map<EventType, DelegateMemberSp<EventHandler, void(void)>> eventHandlers_;
        std::mutex mutex_;
        int count_ = 0;
    };


    void ReactorExample() {
        Reactor reactor;

        // The reactor's delegates hold weak_ptrs: the caller owns the handlers
        // and keeps them alive while events are dispatched. A handler destroyed
        // meanwhile is skipped, not called through a dangling pointer.
        auto timerHandler = xmake_shared<TimerEventHandler>();
        auto readHandler = xmake_shared<IOReadEventHandler>();
        auto writeHandler = xmake_shared<IOWriteEventHandler>();

        // Register event handlers
        reactor.registerEvent(EventType::Timer, timerHandler);
        reactor.registerEvent(EventType::IORead, readHandler);
        reactor.registerEvent(EventType::IOWrite, writeHandler);

        // Start the reactor to dispatch events
        reactor.dispatchEvents();
    }
}
