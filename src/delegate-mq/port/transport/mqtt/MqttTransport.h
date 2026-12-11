
#ifndef MQTT_TRANSPORT_H
#define MQTT_TRANSPORT_H

/// @file MqttTransport.h
/// @see https://github.com/DelegateMQ/DelegateMQ
/// David Lafreniere, 2025.
/// 
/// @brief Transport callable argument data to/from a remote using MQTT library. 
/// https://github.com/eclipse-paho/paho.mqtt.c
///
/// Carries DelegateMQ binary frames between DelegateMQ apps on one MQTT topic.
/// Other MQTT tools can't read these frames; to expose DataBus topics as
/// readable JSON instead, see tools/bridge/mqtt/MqttBridge.
///
/// The broker defaults to a local one (tcp://localhost:1883, e.g. Mosquitto).
/// Pass a broker URI to Create() to use another. Never point real traffic at
/// a public test broker: anyone can read and publish on it.
///
/// @code
/// MqttTransport t;
/// t.Create(MqttTransport::Type::PUB);                                     // local broker, default topic
/// t.Create(MqttTransport::Type::SUB, "tcp://10.0.0.5:1883", "plant/dmq"); // explicit broker and topic
/// @endcode

// Ensure network byte order functions are available
#if defined(_WIN32) || defined(_WIN64)
    #include <winsock2.h>
    #pragma comment(lib, "ws2_32.lib")
#else
    #include <arpa/inet.h>
#endif

#include "delegate-mq/port/transport/common/ITransport.h"
#include "delegate-mq/port/transport/common/TransportAck.h"
#include "delegate-mq/port/transport/common/ITransportMonitor.h"
#include "delegate-mq/port/transport/common/DmqHeader.h"
#include "MQTTClient.h"

#include <cstring>
#include <string>
#include <random>
#include <vector>
#include <queue>
#include <mutex>
#include <condition_variable>
#include <atomic>

namespace dmq::transport {

/// Received messages MqttTransport drops: `ErrorEvent::code` under
/// `ErrorSource::TRANSPORT` (aux = total drops so far).
enum MqttError : int
{
    MQTT_ERR_TOO_LARGE      = -3,    ///< A received message exceeds BUFFER_SIZE (4096 bytes); dropped
    MQTT_ERR_RX_QUEUE_FULL  = -10    ///< 256 messages awaited Receive(); the oldest was dropped
};

/// @brief MQTT transport example.
/// @note Received messages wait in a queue of 256 for Receive(). A receiver
/// that falls further behind loses the oldest; each drop is counted
/// (GetRxDroppedCount()) and reported (MqttError).
class MqttTransport : public ITransport
{
    XALLOCATOR
public:
    enum class Type
    {
        PUB,
        SUB
    };

    static constexpr const char* DEFAULT_ADDRESS = "tcp://localhost:1883";
    static constexpr const char* DEFAULT_TOPIC   = "dmq/delegate";
    static constexpr int         QOS             = 1;
    static constexpr long        TIMEOUT_MS      = 10000L;

    MqttTransport() = default;

    ~MqttTransport()
    {
        Close();
    }

    MqttTransport(const MqttTransport&) = delete;
    MqttTransport& operator=(const MqttTransport&) = delete;

    /// Connect to the broker.
    /// @param[in] type PUB publishes to topic; SUB subscribes to it.
    /// @param[in] address Broker URI, e.g. "tcp://localhost:1883".
    /// @param[in] topic MQTT topic carrying the frames. Both ends must use the same one.
    /// @param[in] clientId MQTT client ID. Must be unique on the broker: a second
    ///   client with the same ID disconnects the first. nullptr (default)
    ///   generates a random one ("dmq-pub-xxxxxxxx" / "dmq-sub-xxxxxxxx").
    /// @return 0 (MQTTCLIENT_SUCCESS) on success, otherwise a Paho error code.
    int Create(Type type, const char* address = DEFAULT_ADDRESS,
               const char* topic = DEFAULT_TOPIC, const char* clientId = nullptr)
    {
        const std::lock_guard<dmq::RecursiveMutex> lock(m_mutex);
        int rc = MQTTCLIENT_FAILURE;
        if (address == nullptr || topic == nullptr || *topic == '\0')
            return MQTTCLIENT_NULL_PARAMETER;
        if (type != Type::PUB && type != Type::SUB)
            return MQTTCLIENT_BAD_STRUCTURE;

        // Clean up any existing client before re-opening
        Close();

        m_topic = topic;
        const std::string id = clientId ? std::string(clientId) : MakeClientId(type);
        DMQ_LOG_INF("MqttTransport", "broker %s, topic %s, client %s", address, m_topic.c_str(), id.c_str());

        {
            std::lock_guard<std::mutex> q_lock(m_queueMtx);
            while (!m_rxQueue.empty()) {
                m_rxQueue.pop();
            }
            m_stop = false;
        }

        MQTTClient_connectOptions conn_opts = MQTTClient_connectOptions_initializer;
        m_type = type;
        if (m_type == Type::PUB)
        {
            if ((rc = MQTTClient_create(&m_client, address, id.c_str(),
                MQTTCLIENT_PERSISTENCE_NONE, NULL)) != MQTTCLIENT_SUCCESS)
            {
                m_client = nullptr;
                return rc;
            }

            conn_opts.keepAliveInterval = 20;
            conn_opts.cleansession = 1;
            if ((rc = MQTTClient_connect(m_client, &conn_opts)) != MQTTCLIENT_SUCCESS)
            {
                MQTTClient_destroy(&m_client);
                m_client = nullptr;
                return rc;
            }
        }
        else if (m_type == Type::SUB)
        {
            if ((rc = MQTTClient_create(&m_client, address, id.c_str(),
                MQTTCLIENT_PERSISTENCE_NONE, NULL)) != MQTTCLIENT_SUCCESS)
            {
                m_client = nullptr;
                return rc;
            }

            // Register callbacks to populate internal queue
            if ((rc = MQTTClient_setCallbacks(m_client, this, connlost, msgarrvd, delivered)) != MQTTCLIENT_SUCCESS)
            {
                MQTTClient_destroy(&m_client);
                m_client = nullptr;
                return rc;
            }

            conn_opts.keepAliveInterval = 20;
            conn_opts.cleansession = 1;
            if ((rc = MQTTClient_connect(m_client, &conn_opts)) != MQTTCLIENT_SUCCESS)
            {
                MQTTClient_destroy(&m_client);
                m_client = nullptr;
                return rc;
            }

            if ((rc = MQTTClient_subscribe(m_client, m_topic.c_str(), QOS)) != MQTTCLIENT_SUCCESS)
            {
                MQTTClient_disconnect(m_client, 1000);
                MQTTClient_destroy(&m_client);
                m_client = nullptr;
                return rc;
            }
        }
        return MQTTCLIENT_SUCCESS;
    }

    void Close()
    {
        const std::lock_guard<dmq::RecursiveMutex> lock(m_mutex);
        if (m_client)
        {
            if (m_type == Type::SUB)
            {
                MQTTClient_unsubscribe(m_client, m_topic.c_str());
            }
            MQTTClient_disconnect(m_client, 1000);
            MQTTClient_destroy(&m_client);
            m_client = nullptr;
        }

        // Wake up any blocked Receive
        {
            std::lock_guard<std::mutex> q_lock(m_queueMtx);
            m_stop = true;
        }
        m_queueCv.notify_all();
    }

    virtual int Send(const dmq::ByteWriter& os, const DmqHeader& header) override
    {
        const std::lock_guard<dmq::RecursiveMutex> lock(m_mutex);
        if (os.fail() || !m_client)
            return -1;

        // Get payload data without string copy if possible
        const dmq::ByteWriter& payload = os;
        if (payload.size() > (BUFFER_SIZE - DmqHeader::HEADER_SIZE)) {
            return -1;
        }
        uint16_t payloadLen = static_cast<uint16_t>(payload.size());

        // Prepare header values in Network Byte Order
        DmqHeader wireHeader = header;
        wireHeader.SetLength(payloadLen);
        wireHeader.Encode(m_sendBuffer);

        if (payloadLen > 0) {
            memcpy(m_sendBuffer + DmqHeader::HEADER_SIZE, payload.data(), payloadLen);
        }

        size_t totalSize = DmqHeader::HEADER_SIZE + payloadLen;

        MQTTClient_message pubmsg = MQTTClient_message_initializer;
        MQTTClient_deliveryToken token;
        
        pubmsg.payload = static_cast<void*>(m_sendBuffer);
        pubmsg.payloadlen = static_cast<int>(totalSize);
        pubmsg.qos = QOS;
        pubmsg.retained = 0;

        int rc;
        if ((rc = MQTTClient_publishMessage(m_client, m_topic.c_str(), &pubmsg, &token)) != MQTTCLIENT_SUCCESS)
        {
            return -1;
        }
        return 0;
    }

    virtual int Receive(dmq::ByteReader& is, DmqHeader& header) override
    {
        is.assign(nullptr, 0);   // nothing until a message arrives
        std::unique_lock<std::mutex> q_lock(m_queueMtx);
        
        // Wait for data or stop signal
        if (m_queueCv.wait_for(q_lock, m_recvTimeout, [this] { return !m_rxQueue.empty() || m_stop; }))
        {
            if (m_stop) return -1;

            if (m_rxQueue.empty()) return RECEIVE_NO_DATA;

            // Pop message
            // Kept in a member: the ByteReader views it until the next Receive()
            m_rxMsg = std::move(m_rxQueue.front());
            m_rxQueue.pop();
            const std::vector<char>& msg = m_rxMsg;
            q_lock.unlock(); // Release queue lock before processing

            if (msg.size() < DmqHeader::HEADER_SIZE) return -1;

            // 1. Read Header (Network Byte Order)
            header.Decode(msg.data());

            if (!header.IsValid()) return -1;

            // 2. Write payload. One message per MQTT publish: the header length
            // must match exactly. Anything else is malformed and must not be
            // delivered (cut short) or ACKed.
            uint16_t payloadSize = header.GetLength();
            if (payloadSize != msg.size() - DmqHeader::HEADER_SIZE)
                return -1;

            if (payloadSize > 0) {
                is.assign(msg.data() + DmqHeader::HEADER_SIZE, payloadSize);
            }

            // 3. ACK Logic
            // ACK step (common/TransportAck.h). Only with a send transport set
            // (SetSendTransport()): an ACK published on this transport's own topic
            // would never reach a PUB sender, which doesn't subscribe to it
            AckReceived(header, m_transportMonitor, m_sendTransport, "MqttTransport");
            return 0;
        }

        return RECEIVE_NO_DATA; // Timeout
    }

    /// Call this and SetSendTransport() before starting the receive loop:
    /// Receive() reads both without a lock.
    void SetTransportMonitor(ITransportMonitor* transportMonitor)
    {
        m_transportMonitor = transportMonitor;
    }

    /// Where received messages are ACKed (common/TransportAck.h). None by
    /// default: an ACK published on this transport's topic can't reach a PUB
    /// sender, which doesn't subscribe to it. For RELIABLE delivery over MQTT,
    /// set a PUB transport on a reply topic the sender subscribes to (its
    /// TransportMonitor then gets the ACKs).
    void SetSendTransport(ITransport* sendTransport)
    {
        m_sendTransport = sendTransport;
    }

    void SetRecvTimeout(std::chrono::milliseconds timeout)
    {
        std::lock_guard<std::mutex> q_lock(m_queueMtx);
        m_recvTimeout = timeout;
    }

    /// @brief Received messages dropped: receive queue full, or too large.
    uint32_t GetRxDroppedCount() const { return m_rxDropped.load(); }

private:
    /// Random client ID, so two apps (or two runs) never share one by accident.
    static std::string MakeClientId(Type type)
    {
        static const char hex[] = "0123456789abcdef";
        std::random_device rd;
        std::string id = (type == Type::PUB) ? "dmq-pub-" : "dmq-sub-";
        for (int i = 0; i < 8; ++i)
            id += hex[rd() & 0xF];
        return id;
    }

    static void delivered(void* context, MQTTClient_deliveryToken dt)
    {
        (void)context;
        (void)dt;
    }

    // Callback running on Paho Thread
    static int msgarrvd(void* context, char* topicName, int topicLen, MQTTClient_message* message)
    {
        (void)topicLen;
        MqttTransport* instance = static_cast<MqttTransport*>(context);
        if (instance && message && message->payloadlen > 0 && message->payload != nullptr)
        {
            const size_t len = static_cast<size_t>(message->payloadlen);
            if (len <= BUFFER_SIZE)
            {
                std::vector<char> data(len);
                std::memcpy(data.data(), message->payload, len);

                bool dropped = false;
                {
                    std::lock_guard<std::mutex> lock(instance->m_queueMtx);
                    if (instance->m_rxQueue.size() >= MAX_RX_QUEUE) {
                        instance->m_rxQueue.pop(); // drop oldest when receiver stalls
                        dropped = true;
                    }
                    instance->m_rxQueue.push(std::move(data));
                }
                instance->m_queueCv.notify_one();
                if (dropped)
                    instance->ReportRxDrop(MQTT_ERR_RX_QUEUE_FULL, "receive queue full, oldest message dropped");
            }
            else
            {
                instance->ReportRxDrop(MQTT_ERR_TOO_LARGE, "message larger than BUFFER_SIZE dropped");
            }
        }

        MQTTClient_freeMessage(&message);
        MQTTClient_free(topicName);
        return 1;
    }

    /// A received message dropped: counted (GetRxDroppedCount()), reported
    /// through dmq::ReportError (ErrorSource::TRANSPORT, aux = total drops),
    /// and logged for the first and every 100th. Outside m_queueMtx.
    void ReportRxDrop(MqttError err, const char* what)
    {
        const uint32_t n = m_rxDropped.load() + 1;   // only the Paho thread writes it
        m_rxDropped.store(n);
        if (n == 1 || n % 100 == 0)
            DMQ_LOG_WRN("MqttTransport", "%s (%u dropped so far)", what, static_cast<unsigned>(n));
        dmq::ReportError(dmq::ErrorSource::TRANSPORT, static_cast<int>(err), static_cast<int>(n), 0, 0, "MqttTransport");
    }

    static void connlost(void* context, char* cause)
    {
        (void)context;
        DMQ_LOG_ERR("MqttTransport", "connection lost: %s", cause ? cause : "unknown");
    }

    MQTTClient m_client = nullptr;
    std::string m_topic = DEFAULT_TOPIC;
    ITransportMonitor* m_transportMonitor = nullptr;
    ITransport* m_sendTransport = nullptr;   ///< SetSendTransport(); none: no ACKs
    Type m_type = Type::PUB;

    std::chrono::milliseconds m_recvTimeout = std::chrono::milliseconds(1000);

    // Thread-safe Queue for bridging Paho callback to ITransport::Receive
    static constexpr size_t MAX_RX_QUEUE = 256;
    std::queue<std::vector<char>> m_rxQueue;
    std::vector<char> m_rxMsg;   ///< The message Receive() last returned (the reader views it)
    std::mutex m_queueMtx;
    std::condition_variable m_queueCv;
    bool m_stop = false;
    std::atomic<uint32_t> m_rxDropped{ 0 };   ///< Received messages dropped (see ReportRxDrop())

    static constexpr size_t BUFFER_SIZE = 4096;
    char m_sendBuffer[BUFFER_SIZE] = { 0 };
    dmq::RecursiveMutex m_mutex;
};

}

#endif // MQTT_TRANSPORT_H