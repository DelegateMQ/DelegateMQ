#include "delegate-mq/DelegateMQ.h"
#include <iostream>
#include <vector>
#include <string>

using namespace dmq::databus;

class MockTransport : public dmq::transport::ITransport {
public:
    int Send(const dmq::ByteWriter&, const dmq::transport::DmqHeader&) override { return 0; }
    int Receive(dmq::ByteReader&, dmq::transport::DmqHeader&) override { return -1; }
};

// Simulates a successful low-level read (result == 0) that carries a corrupt/wrong
// DmqHeader marker, exercising Participant::ProcessIncoming()'s framing check.
class BadMarkerTransport : public dmq::transport::ITransport {
public:
    int Send(const dmq::ByteWriter&, const dmq::transport::DmqHeader&) override { return 0; }
    int Receive(dmq::ByteReader&, dmq::transport::DmqHeader& header) override {
        header.SetMarker(0x0000); // Not dmq::transport::DmqHeader::MARKER
        return 0;
    }
};

// A serializer that can be made to fail
template <typename T>
class FailingSerializer : public dmq::ISerializer<void(T)> {
public:
    bool fail = false;
    dmq::ByteWriter& Write(dmq::ByteWriter& os, const T& data) override {
        if (fail) {
            // Note: Test 2 assumes this exception is caught by the RemoteChannel layer
            // and converted into a dmq::DelegateError::ERR_SERIALIZE.
            throw std::runtime_error("Serialization failed");
        }
        // Simple mock write
        os.write("x", 1);
        return os;
    }
    dmq::ByteReader& Read(dmq::ByteReader& is, T& data) override {
        char c;
        is.read(&c, 1);
        return is;
    }
};

int DataBusErrorTest() {
    std::cout << "Starting DataBusErrorTest..." << std::endl;

    // Test 1: ERR_NO_SERIALIZER
    {
        DataBus::ResetForTesting();
        MockTransport transport;
        auto participant = dmq::xmake_shared<Participant>(transport);
        
        participant->AddRemoteTopic("test/topic", 100);
        DataBus::AddParticipant(participant);

        dmq::DelegateError capturedError = dmq::DelegateError::SUCCESS;
        dmq::xstring capturedTopic;
        auto conn = DataBus::SubscribeError([&](const dmq::xstring& topic, dmq::DelegateError error) {
            capturedTopic = topic;
            capturedError = error;
        });

        // Publish to a remote topic that has no serializer registered
        DataBus::Publish<int>("test/topic", 42);

        if (capturedTopic == "test/topic" && capturedError == dmq::DelegateError::ERR_NO_SERIALIZER) {
            std::cout << "Test 1 Passed: Caught ERR_NO_SERIALIZER" << std::endl;
        } else {
            std::cerr << "Test 1 Failed! Error: " << (int)capturedError << " Topic: " << capturedTopic << std::endl;
            return 1;
        }
    }

    // Test 2: ERR_SERIALIZE (Forwarded from DelegateRemote)
    {
        DataBus::ResetForTesting();
        MockTransport transport;
        auto participant = std::make_shared<Participant>(transport);
        
        // This test assumes synchronous dispatch (no send thread set).
        // If a send thread were used, we would need a sync mechanism here.
        participant->AddRemoteTopic("test/topic", 100);
        DataBus::AddParticipant(participant);

        FailingSerializer<int> serializer;
        serializer.fail = true; // Make it fail
        DataBus::RegisterSerializer<int>("test/topic", serializer);

        dmq::DelegateError capturedError = dmq::DelegateError::SUCCESS;
        dmq::xstring capturedTopic;
        auto conn = DataBus::SubscribeError([&](const dmq::xstring& topic, dmq::DelegateError error) {
            capturedTopic = topic;
            capturedError = error;
        });

        // This should trigger ERR_SERIALIZE inside DelegateRemote, which should be forwarded
        DataBus::Publish<int>("test/topic", 42);

        if (capturedTopic == "test/topic" && capturedError == dmq::DelegateError::ERR_SERIALIZE) {
            std::cout << "Test 2 Passed: Caught ERR_SERIALIZE" << std::endl;
        } else {
            std::cerr << "Test 2 Failed! Error: " << (int)capturedError << " Topic: " << capturedTopic << std::endl;
            return 1;
        }
    }

    // Test 3: ERR_NO_SERIALIZER fires only once per topic regardless of publish count
    {
        DataBus::ResetForTesting();
        MockTransport transport;
        auto participant = std::make_shared<Participant>(transport);

        participant->AddRemoteTopic("test/topic", 100);
        DataBus::AddParticipant(participant);

        int errorCount = 0;
        auto conn = DataBus::SubscribeError([&](const dmq::xstring&, dmq::DelegateError) {
            ++errorCount;
        });

        DataBus::Publish<int>("test/topic", 1);
        DataBus::Publish<int>("test/topic", 2);
        DataBus::Publish<int>("test/topic", 3);

        if (errorCount == 1) {
            std::cout << "Test 3 Passed: ERR_NO_SERIALIZER reported once despite 3 publishes" << std::endl;
        } else {
            std::cerr << "Test 3 Failed! errorCount=" << errorCount << " (expected 1)" << std::endl;
            return 1;
        }
    }

    // Test 4: ResetForTesting() clears dedup state so errors fire again in the next test
    {
        DataBus::ResetForTesting();
        MockTransport transport;
        auto participant = std::make_shared<Participant>(transport);

        participant->AddRemoteTopic("test/topic", 100);
        DataBus::AddParticipant(participant);

        dmq::DelegateError capturedError = dmq::DelegateError::SUCCESS;
        auto conn = DataBus::SubscribeError([&](const dmq::xstring&, dmq::DelegateError error) {
            capturedError = error;
        });

        DataBus::Publish<int>("test/topic", 42);

        if (capturedError == dmq::DelegateError::ERR_NO_SERIALIZER) {
            std::cout << "Test 4 Passed: Error fires again after ResetForTesting()" << std::endl;
        } else {
            std::cerr << "Test 4 Failed! Error: " << (int)capturedError << std::endl;
            return 1;
        }
    }

    // Test 5: ERR_TRANSPORT_RECEIVE reported when Receive() succeeds but the
    // DmqHeader marker is corrupt (Participant::ProcessIncoming() framing check).
    {
        DataBus::ResetForTesting();
        BadMarkerTransport transport;
        auto participant = dmq::xmake_shared<Participant>(transport);
        DataBus::AddParticipant(participant);

        dmq::DelegateError capturedError = dmq::DelegateError::SUCCESS;
        auto conn = DataBus::SubscribeError([&](const dmq::xstring&, dmq::DelegateError error) {
            capturedError = error;
        });

        participant->ProcessIncoming();

        if (capturedError == dmq::DelegateError::ERR_TRANSPORT_RECEIVE) {
            std::cout << "Test 5 Passed: Caught ERR_TRANSPORT_RECEIVE on bad marker" << std::endl;
        } else {
            std::cerr << "Test 5 Failed! Error: " << (int)capturedError << std::endl;
            return 1;
        }
    }

    // Test 6: Participant::ProcessIncoming() reports ERR_TRANSPORT_RECEIVE on
    // negative transport errors, ignores RECEIVE_NO_DATA, and suppresses errors
    // when SetStopping(true) is active. Also verifies ForwardParticipantErrors()
    // respects DataBus::EnableContinuousErrors() dynamically.
    {
        struct ScriptedRecvTransport : public dmq::transport::ITransport {
            int nextResult = dmq::transport::ITransport::RECEIVE_NO_DATA;
            int Send(const dmq::ByteWriter&, const dmq::transport::DmqHeader&) override { return 0; }
            int Receive(dmq::ByteReader&, dmq::transport::DmqHeader&) override { return nextResult; }
        };

        DataBus::ResetForTesting();
        DataBus::EnableContinuousErrors(false);
        ScriptedRecvTransport transport;
        auto participant = dmq::xmake_shared<Participant>(transport);
        auto fwdConn = DataBus::ForwardParticipantErrors(*participant);

        int errorCount = 0;
        dmq::DelegateError lastError = dmq::DelegateError::SUCCESS;
        auto conn = DataBus::SubscribeError([&](const dmq::xstring&, dmq::DelegateError error) {
            lastError = error;
            ++errorCount;
        });

        // RECEIVE_NO_DATA must NOT trigger an error
        transport.nextResult = dmq::transport::ITransport::RECEIVE_NO_DATA;
        DMQ_ASSERT_TRUE(participant->ProcessIncoming() == dmq::transport::ITransport::RECEIVE_NO_DATA);
        DMQ_ASSERT_TRUE(errorCount == 0);

        // Negative result MUST trigger ERR_TRANSPORT_RECEIVE (latched once by default)
        transport.nextResult = -1;
        DMQ_ASSERT_TRUE(participant->ProcessIncoming() == -1);
        DMQ_ASSERT_TRUE(participant->ProcessIncoming() == -1);
        DMQ_ASSERT_TRUE(errorCount == 1);
        DMQ_ASSERT_TRUE(lastError == dmq::DelegateError::ERR_TRANSPORT_RECEIVE);

        // EnableContinuousErrors(true) after ForwardParticipantErrors() takes effect dynamically
        DataBus::EnableContinuousErrors(true);
        DMQ_ASSERT_TRUE(participant->ProcessIncoming() == -1);
        DMQ_ASSERT_TRUE(errorCount == 2);

        // SetStopping(true) suppresses shutdown receive errors
        participant->SetStopping(true);
        DMQ_ASSERT_TRUE(participant->ProcessIncoming() == -1);
        DMQ_ASSERT_TRUE(errorCount == 2);
        DataBus::EnableContinuousErrors(false);

        std::cout << "Test 6 Passed: ProcessIncoming negative error, RECEIVE_NO_DATA, SetStopping, ForwardParticipantErrors" << std::endl;
    }

    std::cout << "DataBusErrorTest Finished Successfully!" << std::endl;
    return 0;
}

// Test 6: ERR_CAPACITY_EXCEEDED reported when adding more than MAX_PARTICIPANTS
// participants. This intentionally triggers the same "report, then hard fault"
// hybrid as the ERR_TYPE_MISMATCH sites — InternalAddParticipant() calls
// InternalReportLatchedError() and then DMQ_ASSERT(), which calls FaultHandler()
// and aborts the process. Since it genuinely aborts, this is for manual
// verification only and is disabled by default (same convention as
// DataBusTypeMismatchTest.cpp).
//
// HOW TO VERIFY MANUALLY:
// 1. Set #if 1 below.
// 2. Build and run.
// 3. Confirm output shows the captured ERR_CAPACITY_EXCEEDED error followed by
//    "FaultHandler called" and the application terminating with a non-zero exit code.
int DataBusCapacityTestMain() {
#if 0
    std::cout << "Starting DataBusCapacityTest (EXPECTED TO ABORT)..." << std::endl;
    dmq::databus::DataBus::ResetForTesting();

    MockTransport transport;
    dmq::DelegateError capturedError = dmq::DelegateError::SUCCESS;
    auto conn = dmq::databus::DataBus::SubscribeError([&](const dmq::xstring&, dmq::DelegateError error) {
        capturedError = error;
    });

    // Fill to capacity.
    for (size_t i = 0; i < dmq::MAX_PARTICIPANTS; ++i) {
        dmq::databus::DataBus::AddParticipant(dmq::xmake_shared<Participant>(transport));
    }

    // One more should report ERR_CAPACITY_EXCEEDED, then hard fault.
    std::cout << "Adding one participant beyond MAX_PARTICIPANTS (" << dmq::MAX_PARTICIPANTS << ")..." << std::endl;
    dmq::databus::DataBus::AddParticipant(dmq::xmake_shared<Participant>(transport));

    std::cerr << "ERROR: If you see this, the capacity check did not fault as expected. "
              << "capturedError=" << (int)capturedError << std::endl;
#endif
    return 0;
}

int DataBusErrorTestMain() {
    try {
        return DataBusErrorTest();
    } catch (std::exception& e) {
        std::cerr << "Exception: " << e.what() << std::endl;
        return 1;
    }
}
