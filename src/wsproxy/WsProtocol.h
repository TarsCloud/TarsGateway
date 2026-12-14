#pragma once

#include <string>
#include "util/tc_http.h"

namespace ws
{
constexpr size_t headerLimit = 32768;
bool hasToken(const tars::TC_Http &http, const std::string &header, const std::string &token);
bool validRequest(const tars::TC_HttpRequest &request, const std::string &head);
std::string expectedAccept(const std::string &key);

class Handshake
{
public:
    enum Result { Waiting, Open, Rejected, Invalid };
    Result receive(const std::vector<char> &bytes);
    std::string accept;
    std::string data;
    int status = 0;
    bool closeDelimited = false;
private:
    size_t body = 0;
    size_t length = 0;
    bool chunked = false;
    size_t chunkOffset = 0;
    Result chunks();
};
}
