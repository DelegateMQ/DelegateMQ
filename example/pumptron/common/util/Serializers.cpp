#include "Serializers.h"

namespace pumptron {

dmq::serialization::Serializer<void(PumpCommandMsg)> serCommand;
dmq::serialization::Serializer<void(PumpStatusMsg)>  serStatus;
dmq::serialization::Serializer<void(TelemetryMsg)>   serTelemetry;
dmq::serialization::Serializer<void(AlarmMsg)>       serAlarm;
dmq::serialization::Serializer<void(HeartbeatMsg)>   serHeartbeat;
dmq::serialization::Serializer<void(CoreDumpMsg)>    serCoreDump;
dmq::serialization::Serializer<void(StatusRequestMsg)> serStatusRequest;

} // namespace pumptron
