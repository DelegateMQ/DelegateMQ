#ifndef _LATEST_VALUE_H
#define _LATEST_VALUE_H

namespace Example
{
    /// Latest-value delivery (dmq::util::LatestDelegate, DataBus::SubscribeLatest):
    /// a fast producer, a slow consumer that only needs the newest value
    /// @return true if the final value arrived, every value was either handled or
    /// overwritten, and the consumer handled fewer calls than were produced.
    bool LatestValueExample();
}

#endif
