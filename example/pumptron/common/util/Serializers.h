#ifndef PUMPTRON_SERIALIZERS_H
#define PUMPTRON_SERIALIZERS_H

#include "delegate-mq/DelegateMQ.h"
#include "messages/PumpCommandMsg.h"
#include "messages/PumpStatusMsg.h"
#include "messages/TelemetryMsg.h"
#include "messages/AlarmMsg.h"
#include "messages/HeartbeatMsg.h"
#include "messages/CoreDumpMsg.h"
#include "messages/StatusRequestMsg.h"

namespace pumptron {

// Shared serializer instances. One per message type; referenced by both the
// link wiring (Topology.h) and DataBus::RegisterSerializer.
extern dmq::serialization::Serializer<void(PumpCommandMsg)> serCommand;
extern dmq::serialization::Serializer<void(PumpStatusMsg)>  serStatus;
extern dmq::serialization::Serializer<void(TelemetryMsg)>   serTelemetry;
extern dmq::serialization::Serializer<void(AlarmMsg)>       serAlarm;
extern dmq::serialization::Serializer<void(HeartbeatMsg)>   serHeartbeat;
extern dmq::serialization::Serializer<void(CoreDumpMsg)>    serCoreDump;
extern dmq::serialization::Serializer<void(StatusRequestMsg)> serStatusRequest;

} // namespace pumptron

#endif
