#include "WsProxy.h"
#include "WsProtocol.h"
#include "proxybase/ProxyUtils.h"
#include "util/tc_socket_async.h"
#include <atomic>
#include <chrono>

using namespace std;
using namespace tars;

namespace ws
{
namespace
{
using Clock = chrono::steady_clock;
using Block = Buffer::Buffer;
struct Session;
using SessionPtr = shared_ptr<Session>;

shared_ptr<TC_SocketAsyncCore> core;
mutex registry;
unordered_map<uint64_t, SessionPtr> sessions;
uint64_t sequence = 0;
size_t maxConnections, maxBuffered;
int handshakeMs, idleSeconds, connectMs;
bool stopping = false;

// Network input is consumed in parser order, before dispatch to servant threads.
// Only the handshake is dispatched, tagged with a process-local session number.
constexpr size_t prefix = 1 + sizeof(uint64_t);

struct Session : TC_SocketAsync::RequestCallback
{
    mutex lock;
    enum State { Routing, Connecting, Open, Closed } state = Routing;
    Clock::time_point last = Clock::now();
    CurrentPtr current;
    TC_SocketAsyncPtr socket;
    shared_ptr<AccessLog> log;
    AddrPrx node;
    Handshake handshake;
    string pending;
    bool checkEof = false;
    shared_ptr<atomic<size_t>> queued = make_shared<atomic<size_t>>(0);

    void finishHandshake(int code)
    {
        if (log)
        {
            log->status = code;
            log->iRet = code == 101 ? 0 : -1;
            log.reset();
        }
        if (node)
        {
            node->doFinish(code == 502 || code == 504);
            node = nullptr;
        }
    }

    void close(int error = 0, bool clientGone = false)
    {
        if (state == Closed) return;
        state = Closed;
        finishHandshake(error ? error : 499);
        if (current && !clientGone)
        {
            if (error) ProxyUtils::doErrorRsp(error, current, EPT_HTTP_PROXY);
            else current->close();
        }
        current = nullptr;
    }

    // Count buffers until the async transport releases them, not just until
    // sendRequest returns. Dropping an individual block would corrupt the tunnel.
    void send(const char *data, size_t size)
    {
        if (!size) return;
        auto bytes = queued;
        if (size > maxBuffered || bytes->load() > maxBuffered - size)
        {
            close();
            return;
        }
        auto raw = new Block(data, size);
        *bytes += size;
        shared_ptr<Block> block(raw, [bytes, size](Block *p) {
            delete p;
            *bytes -= size;
        });
        socket->sendRequest(block);
    }

    bool fromClient(const vector<char> &data)
    {
        lock_guard<mutex> guard(lock);
        if (state == Closed) return false;
        if (state == Open)
        {
            last = Clock::now();
            send(data.data(), data.size());
        }
        else if (data.size() <= maxBuffered - pending.size())
            pending.append(data.data(), data.size());
        else
            close(400);
        return state != Closed;
    }

    void onSucc(const vector<char> &data) override
    {
        lock_guard<mutex> guard(lock);
        checkEof = true;
        try
        {
            if (state == Open)
            {
                last = Clock::now();
                current->sendResponse(data.data(), data.size());
                return;
            }
            if (state != Connecting) return;
            auto result = handshake.receive(data);
            if (result == Handshake::Waiting) return;
            if (result == Handshake::Invalid) return close(502);
            finishHandshake(handshake.status);
            current->sendResponse(handshake.data.data(), handshake.data.size());
            if (result == Handshake::Rejected) return close();
            state = Open;
            last = Clock::now();
            handshake = Handshake();
            send(pending.data(), pending.size());
            string().swap(pending);
        }
        catch (const exception &)
        {
            close(state == Connecting ? 502 : 0);
        }
    }

    void onClose() override
    {
        lock_guard<mutex> guard(lock);
        upstreamEnded();
    }

    // A short read and FIN may share one edge notification. The transport
    // stops on the short read. Check once on the same event loop without
    // consuming any pending data or waiting for another read notification.
    void checkPeer()
    {
        if (!checkEof || state == Closed) return;
        checkEof = false;
        char byte;
        if (::recv(socket->getfd(), &byte, 1, MSG_PEEK) == 0) upstreamEnded();
    }

    void upstreamEnded()
    {
        if (state == Connecting && handshake.closeDelimited)
        {
            finishHandshake(handshake.status);
            current->sendResponse(handshake.data.data(), handshake.data.size());
            close();
        }
        else close(state == Connecting ? 502 : 0);
    }
};

// release() can synchronously invoke onClose. Run it outside both locks on
// the upstream event loop, never inside a transport's own read callback.
void sweep(bool shutdown)
{
    vector<TC_SocketAsyncPtr> retired;
    const auto now = Clock::now();
    {
        lock_guard<mutex> guard(registry);
        for (auto it = sessions.begin(); it != sessions.end(); )
        {
            auto session = it->second;
            lock_guard<mutex> hold(session->lock);
            auto age = now - session->last;
            if (!shutdown) session->checkPeer();
            if (shutdown) session->close(0, true);
            else if (session->state == Session::Open)
            {
                if (idleSeconds && age >= chrono::seconds(idleSeconds)) session->close();
            }
            else if (age >= chrono::milliseconds(handshakeMs)) session->close(504);
            if (session->state != Session::Closed) { ++it; continue; }
            if (session->socket) retired.push_back(std::move(session->socket));
            it = sessions.erase(it);
        }
    }
    for (auto &socket : retired) core->release(socket);
}

void disconnected(Buffer *in)
{
    unique_ptr<SessionPtr> owner(static_cast<SessionPtr *>(in->getContextData()));
    lock_guard<mutex> guard((*owner)->lock);
    (*owner)->close(0, true);
}
}

void start(const TC_Config &conf)
{
    const auto connections = stoi(conf.get("/main/websocket<max_connections>", "10000"));
    const auto buffered = stoi(conf.get("/main/websocket<max_send_buffer>", "1048576"));
    handshakeMs = stoi(conf.get("/main/websocket<handshake_timeout>", "5000"));
    connectMs = stoi(conf.get("/main/websocket<connect_timeout>", "3000"));
    idleSeconds = stoi(conf.get("/main/websocket<idle_timeout>", "300"));
    if (connections <= 0 || buffered <= 0 || handshakeMs <= 0 || connectMs <= 0 || idleSeconds < 0)
        throw invalid_argument("invalid websocket limits");
    maxConnections = connections;
    maxBuffered = buffered;
    core = make_shared<TC_SocketAsyncCore>();
    core->setConnectTimeout(connectMs);
    core->getEpoller()->postRepeated(100, false, [] { sweep(false); });
    core->start();
}

void stop()
{
    if (!core) return;
    {
        lock_guard<mutex> guard(registry);
        stopping = true;
    }
    core->terminate();
    sweep(true);
    core.reset();
}

bool isHandshake(const vector<char> &packet)
{
    return packet.size() >= prefix && packet.front() == '\0';
}

Buffer::PACKET_TYPE parse(Buffer &in, vector<char> &out)
{
    if (auto context = static_cast<SessionPtr *>(in.getContextData()))
    {
        if (in.empty()) return Buffer::PACKET_LESS;
        auto bytes = in.getBuffers();
        in.clearBuffers();
        return (*context)->fromClient(bytes) ? Buffer::PACKET_LESS : Buffer::PACKET_ERR;
    }
    auto result = Buffer::parseHttp(in, out);
    if (result == Buffer::PACKET_LESS && in.getBufferLength() > headerLimit)
    {
        // Avoid retaining an unbounded incomplete GET header on the shared port.
        string method;
        in.getHeader(5, method);
        if (method == "GET /")
        {
            string partial;
            in.getHeader(headerLimit, partial);
            if (partial.find("\r\n\r\n") == string::npos) return Buffer::PACKET_ERR;
        }
    }
    if (result != Buffer::PACKET_FULL || out.size() < 5 || memcmp(out.data(), "GET /", 5))
        return result;
    const char delimiter[] = "\r\n\r\n";
    auto end = search(out.begin(), out.end(), delimiter, delimiter + 4);
    if (end == out.end()) return result;
    const char upgrade[] = "\r\nupgrade:";
    if (search(out.begin(), end + 4, upgrade, upgrade + sizeof(upgrade) - 1,
               [](unsigned char c, char expected) { return tolower(c) == expected; }) == end + 4)
        return result;
    string head(out.begin(), end + 4);

    TC_HttpRequest req;
    const bool complete = req.decode(head);
    if (!hasToken(req, "Upgrade", "websocket")) return result;

    uint64_t id = 0;
    if (complete && head.size() <= headerLimit && validRequest(req, head))
    {
        lock_guard<mutex> guard(registry);
        if (stopping || sessions.size() >= maxConnections)
            id = UINT64_MAX;
        else
        {
            auto session = make_shared<Session>();
            if (out.size() - head.size() > maxBuffered) return Buffer::PACKET_ERR;
            session->pending.assign(end + 4, out.end());
            sessions.emplace(id = ++sequence, session);
            in.setContextData(new SessionPtr(session), disconnected);
        }
    }
    out.resize(prefix + head.size());
    out[0] = '\0';
    memcpy(out.data() + 1, &id, sizeof(id));
    memcpy(out.data() + prefix, head.data(), head.size());
    return Buffer::PACKET_FULL;
}

bool prepare(const shared_ptr<HandleParam> &param)
{
    const auto &packet = param->current->getRequestBuffer();
    uint64_t id;
    memcpy(&id, packet.data() + 1, sizeof(id));
    if (id == 0 || id == UINT64_MAX)
    {
        ProxyUtils::doErrorRsp(id == 0 ? 400 : 503, param->current, EPT_HTTP_PROXY);
        return false;
    }
    if (!param->httpRequest.decode(packet.data() + prefix, packet.size() - prefix))
    {
        ProxyUtils::doErrorRsp(400, param->current, EPT_HTTP_PROXY);
        return false;
    }
    param->wsId = id;
    return true;
}

void connect(const shared_ptr<HandleParam> &param, const shared_ptr<AccessLog> &log,
             const AddrPrx &proxy, const string &path)
{
    SessionPtr session;
    {
        lock_guard<mutex> guard(registry);
        auto it = sessions.find(param->wsId);
        if (it == sessions.end() || stopping) { param->current->close(); return; }
        session = it->second;
    }
    lock_guard<mutex> guard(session->lock);
    if (session->state != Session::Routing) { param->current->close(); return; }
    session->current = param->current;
    session->log = log;
    session->node = proxy;
    try
    {
        const auto &packet = param->current->getRequestBuffer();
        string request(packet.begin() + prefix, packet.end());
        const auto targetEnd = request.find_first_of("? ", 4);
        request.replace(4, targetEnd - 4, path);
        session->handshake.accept = expectedAccept(param->httpRequest.getHeader("Sec-WebSocket-Key"));
        const auto split = log->proxyAddr.rfind(':');
        if (split == string::npos) return session->close(502);
        TC_Endpoint ep(log->proxyAddr.substr(0, split), stoi(log->proxyAddr.substr(split + 1)), connectMs);
        session->state = Session::Connecting;
        session->socket = core->createSocketAsync(ep, session, Buffer::parseEcho);
        session->socket->setAutoReconnect(false);
        session->socket->setClearBuffer(true);
        session->socket->sendRequest(request);
    }
    catch (const exception &)
    {
        session->close(502);
    }
}
}
