#ifndef CODE_SIZE_DMQ_TEST_TRANSPORT_H
#define CODE_SIZE_DMQ_TEST_TRANSPORT_H

/// @file
/// @brief Not counted. The platform's UDP transport, losing the frames the
/// harness picks (see Harness.h). An application uses
/// dmq::transport::UdpTransport itself.
///
/// Data frames are lost in Send(). The UDP transport sends its ACK from
/// inside Receive(), with its own sendto(), so an ACK is lost by detaching
/// the send transport (which enables the ACK) for one received data frame.

#include "delegate-mq/DelegateMQ.h"
#include "Harness.h"

class TestTransport : public dmq::transport::UdpTransport
{
public:
    int Send(const dmq::ByteWriter& os, const dmq::transport::DmqHeader& header) override
    {
        if (ShouldDrop(header.GetId() == dmq::ACK_REMOTE_ID))
            return 0;   // as if the network lost it
        return dmq::transport::UdpTransport::Send(os, header);
    }

    int Receive(dmq::ByteReader& is, dmq::transport::DmqHeader& header) override
    {
        if (!AckLossPending())
            return dmq::transport::UdpTransport::Receive(is, header);
        dmq::transport::UdpTransport::SetSendTransport(nullptr);   // no ACK for this frame
        const int rc = dmq::transport::UdpTransport::Receive(is, header);
        dmq::transport::UdpTransport::SetSendTransport(m_send);
        if (rc == 0 && header.GetId() != dmq::ACK_REMOTE_ID)
            AckLost();
        return rc;
    }

    // Hides the base's (NetworkNode calls it on this type), to restore it after
    void SetSendTransport(dmq::transport::ITransport* send)
    {
        m_send = send;
        dmq::transport::UdpTransport::SetSendTransport(send);
    }

private:
    dmq::transport::ITransport* m_send = this;   // the base's default
};

#endif
