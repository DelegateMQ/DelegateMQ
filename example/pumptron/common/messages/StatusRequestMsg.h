#ifndef PUMPTRON_STATUS_REQUEST_MSG_H
#define PUMPTRON_STATUS_REQUEST_MSG_H

#include "MessageBase.h"

namespace pumptron {

/// @brief Request for the controller's current status (GUI -> controller),
///        answered with a PumpStatusMsg over request/reply (the GetStatus
///        service, RID_GET_STATUS; see Topology.h). No fields: the request
///        itself is the question.
struct StatusRequestMsg : public MessageBase
{
};

} // namespace pumptron

#endif
