#pragma once

#include "httpproxy/HttpProxy.h"

namespace ws
{
using Buffer = tars::TC_NetWorkBuffer;

void start(const tars::TC_Config &conf);
void stop();
Buffer::PACKET_TYPE parse(Buffer &in, std::vector<char> &out);

// Only the HTTP handshake reaches the servant. The parser consumes tunnel data.
bool isHandshake(const std::vector<char> &packet);
bool prepare(const std::shared_ptr<HandleParam> &param);
void connect(const std::shared_ptr<HandleParam> &param, const std::shared_ptr<AccessLog> &log,
             const AddrPrx &proxy, const std::string &path);
}
