#pragma once

#include "protocol.h"

namespace presserator::host {

class BleTransport {
public:
    BleTransport();
    ~BleTransport();

    BleTransport(const BleTransport&) = delete;
    BleTransport& operator=(const BleTransport&) = delete;

    bool connect(const char* optional_address = nullptr);
    bool status(const char* optional_address = nullptr);
    bool list();
    bool unpair(const char* optional_address = nullptr);
    bool send(const protocol::Packet& packet);

private:
    bool connect_device(const char* optional_address, bool paired_only);
    struct Impl;
    Impl* impl_;
};

} // namespace presserator::host
