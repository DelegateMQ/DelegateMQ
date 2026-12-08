#ifndef CODE_SIZE_DMQ_MESSAGES_H
#define CODE_SIZE_DMQ_MESSAGES_H

// The three commands, with their serialization, and their topics.

#include "delegate-mq/DelegateMQ.h"
#include <string>

struct SetSpeed : public serialize::I
{
    int rpm = 0;

    dmq::ByteWriter& write(::serialize& ms, dmq::ByteWriter& os) override { return ms.write(os, rpm); }
    dmq::ByteReader& read(::serialize& ms, dmq::ByteReader& is) override { return ms.read(is, rpm); }
};

struct SetMode : public serialize::I
{
    std::string name;
    int level = 0;

    dmq::ByteWriter& write(::serialize& ms, dmq::ByteWriter& os) override
    {
        ms.write(os, name);
        return ms.write(os, level);
    }
    dmq::ByteReader& read(::serialize& ms, dmq::ByteReader& is) override
    {
        ms.read(is, name);
        return ms.read(is, level);
    }
};

struct Calibrate : public serialize::I
{
    float gain = 0.0f;
    float offset = 0.0f;

    dmq::ByteWriter& write(::serialize& ms, dmq::ByteWriter& os) override
    {
        ms.write(os, gain);
        return ms.write(os, offset);
    }
    dmq::ByteReader& read(::serialize& ms, dmq::ByteReader& is) override
    {
        ms.read(is, gain);
        return ms.read(is, offset);
    }
};

namespace Topic {
constexpr const char* SET_SPEED = "SetSpeed";
constexpr const char* SET_MODE = "SetMode";
constexpr const char* CALIBRATE = "Calibrate";
constexpr dmq::DelegateRemoteId SET_SPEED_ID = 1;
constexpr dmq::DelegateRemoteId SET_MODE_ID = 2;
constexpr dmq::DelegateRemoteId CALIBRATE_ID = 3;
}

#endif
