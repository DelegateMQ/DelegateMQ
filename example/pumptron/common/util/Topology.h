#ifndef PUMPTRON_TOPOLOGY_H
#define PUMPTRON_TOPOLOGY_H

/// @file Topology.h
/// @brief The one place that defines which topics cross the link, in which
///        direction, and at which reliability tier.
///
/// Both functions are templates over the link type so the exact same wiring
/// applies to a `dmq::databus::LinkNode<...>` (F4 over RS-232, H755 over
/// shared memory) and a `dmq::databus::NetworkNode<...>` (FreeRTOS simulator
/// or ESP32-S3 over UDP). Application
/// code on either side only ever calls DataBus::Publish/Subscribe and never
/// knows which link -- or whether any link -- is in use.

#include "Constants.h"
#include "Serializers.h"
#include "delegate-mq/extras/databus/NetworkNode.h"   // dmq::databus::Delivery

namespace pumptron {

/// Request/reply services, registered the same on both sides (each a remote
/// ID with its request and reply serializers; see ServiceLink.h)
template <typename Link>
void ConfigureServices(Link& link)
{
    link.Services().template AddService<StatusRequestMsg, PumpStatusMsg>(RID_GET_STATUS, serStatusRequest, serStatus);
}

/// Controller side: publishes status/telemetry/alarms, receives commands.
/// @param delivery LOCAL on the controller. A gateway between the GUI and the
///        controller (the NUCLEO-H755's Cortex-M7) wires its GUI link this way
///        with RELAY, so commands from the GUI go on to the controller.
template <typename Link>
void ConfigureControllerLink(Link& link, dmq::databus::Delivery delivery = dmq::databus::Delivery::LOCAL)
{
    using Rel = dmq::databus::Reliability;

    link.template Receive<PumpCommandMsg>(topics::CMD,    RID_CMD,    serCommand,   delivery);
    link.template Receive<HeartbeatMsg>  (topics::HB_GUI, RID_HB_GUI, serHeartbeat, delivery);

    // State changes, alarms: must arrive -> ACK + retry.
    link.template Send<PumpStatusMsg>(topics::STATUS,        RID_STATUS,        serStatus,    Rel::RELIABLE);
    link.template Send<AlarmMsg>     (topics::ALARM,         RID_ALARM,         serAlarm,     Rel::RELIABLE);
    link.template Send<CoreDumpMsg>  (topics::CORE_DUMP,     RID_CORE_DUMP,     serCoreDump,  Rel::RELIABLE);
    // High-rate or self-healing: newest value wins -> fire-and-forget.
    link.template Send<TelemetryMsg> (topics::TELEMETRY,     RID_TELEMETRY,     serTelemetry, Rel::UNRELIABLE);
    link.template Send<HeartbeatMsg> (topics::HB_CONTROLLER, RID_HB_CONTROLLER, serHeartbeat, Rel::UNRELIABLE);

    // Request/reply: the GUI asks for the status, the controller answers
    // (PumpController::Serve() installs the handler)
    ConfigureServices(link);
}

/// GUI side: the mirror image of ConfigureControllerLink().
/// @param delivery LOCAL on the GUI. A gateway wires its controller link this
///        way with RELAY, so the controller's topics go on to the GUI.
template <typename Link>
void ConfigureGuiLink(Link& link, dmq::databus::Delivery delivery = dmq::databus::Delivery::LOCAL)
{
    using Rel = dmq::databus::Reliability;

    link.template Receive<PumpStatusMsg>(topics::STATUS,        RID_STATUS,        serStatus,    delivery);
    link.template Receive<AlarmMsg>     (topics::ALARM,         RID_ALARM,         serAlarm,     delivery);
    link.template Receive<TelemetryMsg> (topics::TELEMETRY,     RID_TELEMETRY,     serTelemetry, delivery);
    link.template Receive<HeartbeatMsg> (topics::HB_CONTROLLER, RID_HB_CONTROLLER, serHeartbeat, delivery);
    link.template Receive<CoreDumpMsg>  (topics::CORE_DUMP,     RID_CORE_DUMP,     serCoreDump,  delivery);

    link.template Send<PumpCommandMsg>(topics::CMD,    RID_CMD,    serCommand,   Rel::RELIABLE);
    link.template Send<HeartbeatMsg>  (topics::HB_GUI, RID_HB_GUI, serHeartbeat, Rel::UNRELIABLE);

    ConfigureServices(link);
}

} // namespace pumptron

#endif
