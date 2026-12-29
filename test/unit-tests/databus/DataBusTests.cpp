#include "delegate-mq/DelegateMQ.h"
#include <iostream>
#include <string>

#if defined(DMQ_DATABUS)

extern int DataBusLocalTestMain();
extern int DataBusQosTestMain();
extern int DataBusDeadlineTestMain();
extern int DataBusRemoteTestMain();
extern int DataBusSpyTestMain();
extern int DataBusBenchmarkTestMain();
extern int DataBusTypeMismatchTestMain();
extern int DataBusErrorTestMain();
extern int DataBusParticipantTestMain();
extern int DataBusCapacityTestMain();
extern int NetworkNodeTestMain();
extern int LinkNodeTestMain();
extern int ThreadMonitorTestMain();
extern int NodeReporterTestMain();
extern int ServiceLinkTestMain();
extern int DataBusDeathTestMain();

// The suites in the order RunDataBusTests() runs them, by name for DMQ_TEST
// (see test/main.cpp): the name is the function's, without "TestMain".
struct NamedDataBusTest { const char* name; int (*run)(); };
static const NamedDataBusTest s_dataBusTests[] = {
    { "DataBusLocal", DataBusLocalTestMain },
    { "DataBusQos", DataBusQosTestMain },
    { "DataBusDeadline", DataBusDeadlineTestMain },
    { "DataBusRemote", DataBusRemoteTestMain },
    { "DataBusSpy", DataBusSpyTestMain },
    { "DataBusBenchmark", DataBusBenchmarkTestMain },
    { "DataBusTypeMismatch", DataBusTypeMismatchTestMain },
    { "DataBusError", DataBusErrorTestMain },
    { "DataBusParticipant", DataBusParticipantTestMain },
    { "DataBusCapacity", DataBusCapacityTestMain },   // Disabled by default (#if 0) — see DataBusErrorTest.cpp
    { "NetworkNode", NetworkNodeTestMain },
    { "LinkNode", LinkNodeTestMain },
    { "ThreadMonitor", ThreadMonitorTestMain },
    { "NodeReporter", NodeReporterTestMain },
    { "ServiceLink", ServiceLinkTestMain },
    { "DataBusDeath", DataBusDeathTestMain },   // child processes: calls that must fault
};

// Runs the suite with this name. Returns false if there is none.
bool RunNamedDataBusTest(const std::string& name) {
    for (const auto& t : s_dataBusTests) {
        if (name == t.name) {
            t.run();
            return true;
        }
    }
    return false;
}

void PrintDataBusTestNames() {
    for (const auto& t : s_dataBusTests)
        std::cout << "  " << t.name << std::endl;
}

void RunDataBusTests() {
    std::cout << "--- Running DataBus Unit Tests ---" << std::endl;
    for (const auto& t : s_dataBusTests)
        t.run();
    std::cout << "--- DataBus Unit Tests Completed ---" << std::endl;
}

#endif
