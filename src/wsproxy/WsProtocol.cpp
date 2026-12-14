#include "WsProtocol.h"
#include "util/tc_base64.h"
#include "util/tc_sha.h"

using namespace std;
using namespace tars;

namespace ws
{
bool hasToken(const TC_Http &http, const string &header, const string &token)
{
    for (const auto &value : http.getHeaderMulti(header))
        for (const auto &item : TC_Common::sepstr<string>(value, ","))
            if (TC_Common::lower(TC_Common::trim(item)) == token)
                return true;
    return false;
}

bool validRequest(const TC_HttpRequest &request, const string &head)
{
    const auto key = request.getHeader("Sec-WebSocket-Key");
    const auto lineEnd = head.find("\r\n");
    if (lineEnd == string::npos || lineEnd < 14 || head.compare(0, 5, "GET /") ||
        head.compare(lineEnd - 9, 9, " HTTP/1.1") || head.find(' ', 4) != lineEnd - 9 ||
        request.getHeaderMulti("Host").size() != 1 || request.getHost().empty() ||
        !hasToken(request, "Connection", "upgrade") || !hasToken(request, "Upgrade", "websocket") ||
        request.getHeaderMulti("Sec-WebSocket-Version").size() != 1 ||
        request.getHeader("Sec-WebSocket-Version") != "13" ||
        request.getHeaderMulti("Sec-WebSocket-Key").size() != 1 || key.size() != 24 ||
        request.hasHeader("Transfer-Encoding") || request.hasHeader("Expect") ||
        (request.hasHeader("Content-Length") && (request.getHeaderMulti("Content-Length").size() != 1 ||
                                                request.getHeader("Content-Length") != "0")))
        return false;
    const auto decoded = TC_Base64::decode(key);
    return decoded.size() == 16 && TC_Base64::encode(decoded) == key;
}

string expectedAccept(const string &key)
{
    string input = key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    auto digest = TC_SHA::sha1bin(input.data(), input.size());
    return TC_Base64::encode(digest.data(), digest.size());
}

// Keep the rejection response in wire form, including chunk boundaries and trailers.
static const size_t rejectionLimit = 1024 * 1024;
Handshake::Result Handshake::chunks()
{
    while (true)
    {
        auto end = data.find("\r\n", chunkOffset);
        if (end == string::npos) return Waiting;
        string digits = data.substr(chunkOffset, end - chunkOffset);
        digits = digits.substr(0, digits.find(';'));
        if (digits.empty() || digits.find_first_not_of("0123456789abcdefABCDEF") != string::npos)
            return Invalid;
        auto n = stoull(digits, nullptr, 16);
        if (n > rejectionLimit) return Invalid;
        if (n == 0)
        {
            auto tail = data.find("\r\n\r\n", end);
            if (tail == string::npos) return Waiting;
            data.resize(tail + 4);
            return Rejected;
        }
        if (data.size() < end + 4 + n) return Waiting;
        if (data.compare(end + 2 + n, 2, "\r\n")) return Invalid;
        chunkOffset = end + 4 + n;
    }
}

Handshake::Result Handshake::receive(const vector<char> &bytes)
{
    data.append(bytes.data(), bytes.size());
    while (!body)
    {
        auto end = data.find("\r\n\r\n");
        if (end == string::npos) return data.size() > headerLimit ? Invalid : Waiting;
        if (end + 4 > headerLimit || end < 12 || data.find(' ', 9) != 12 ||
            (data.compare(0, 9, "HTTP/1.1 ") && data.compare(0, 9, "HTTP/1.0 ")) ||
            data.find_first_not_of("0123456789", 9) != 12) return Invalid;
        // decode() treats trailing bytes as HTTP content and synthesizes
        // Content-Length. Only inspect the wire headers here.
        struct ResponseHead : TC_HttpResponse
        {
            using TC_HttpResponse::parseResponseHeaderString;
        } response;
        response.parseResponseHeaderString(data.data(), data.data() + end + 2);
        status = response.getStatus();
        if (status == 101)
        {
            if (data.compare(0, 12, "HTTP/1.1 101") ||
                !hasToken(response, "Connection", "upgrade") || !hasToken(response, "Upgrade", "websocket") ||
                response.hasHeader("Content-Length") ||
                response.hasHeader("Transfer-Encoding") ||
                response.getHeaderMulti("Sec-WebSocket-Accept").size() != 1 ||
                response.getHeader("Sec-WebSocket-Accept") != accept)
                return Invalid;
            return Open; // data may already contain the first server frame
        }
        if (status < 100 || status > 599) return Invalid;
        if (status < 200)
        {
            data.erase(0, end + 4);
            continue;
        }
        body = chunkOffset = end + 4;
        chunked = hasToken(response, "Transfer-Encoding", "chunked");
        if (response.getHeaderMulti("Content-Length").size() > 1 ||
            (chunked && response.hasHeader("Content-Length"))) return Invalid;
        if (status == 204 || status == 304) { data.resize(body); return Rejected; }
        if (!chunked && response.hasHeader("Content-Length"))
        {
            auto value = response.getHeader("Content-Length");
            if (value.empty() || value.find_first_not_of("0123456789") != string::npos) return Invalid;
            auto n = stoull(value);
            if (n > rejectionLimit) return Invalid;
            length = n;
        }
        else if (!chunked) closeDelimited = true;
    }
    if (data.size() - body > rejectionLimit) return Invalid;
    if (chunked) return chunks();
    if (closeDelimited || data.size() - body < length) return Waiting;
    data.resize(body + length);
    return Rejected;
}
}
