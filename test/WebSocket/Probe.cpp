// Local transport probe only. The handshake uses a fixed test key.
#include "servant/Application.h"
#include "util/tc_network_buffer.h"
#include <fstream>
using namespace tars;
using namespace std;

namespace {
const string key = "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n";
const string acceptResponse =
    "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\n"
    "Connection: Upgrade\r\nSec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n\r\n";
const string okResponse = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nOK";

TC_NetWorkBuffer::PACKET_TYPE parse(TC_NetWorkBuffer &in, vector<char> &out)
{
    static int upgraded;
    if (in.getContextData() == &upgraded)
        return TC_NetWorkBuffer::parseEcho(in, out);

    auto status = TC_NetWorkBuffer::parseHttp(in, out);
    if (status == TC_NetWorkBuffer::PACKET_FULL &&
        string(out.begin(), out.end()).find(key) != string::npos)
        in.setContextData(&upgraded);
    return status;
}

class Probe : public Servant
{
    // The test config uses a single handler thread.
    map<uint32_t, CurrentPtr> sessions;
public:
    void initialize() override {}
    void destroy() override { sessions.clear(); }

    int doRequest(CurrentPtr current, vector<char> &) override
    {
        current->setResponse(false);
        const auto &data = current->getRequestBuffer();
        const auto id = current->getUId();
        auto it = sessions.find(id);
        if (it != sessions.end())
        {
            // Use the retained handshake Current, as an upstream callback would.
            it->second->sendResponse(data.data(), data.size());
            return 0;
        }
        const bool upgrade = string(data.begin(), data.end()).find(key) != string::npos;
        if (upgrade)
            sessions[id] = current;
        const auto &response = upgrade ? acceptResponse : okResponse;
        current->sendResponse(response.data(), response.size());
        return 0;
    }

    int doClose(CurrentPtr current) override
    {
        if (sessions.erase(current->getUId()))
            ofstream("closed") << current->getUId() << endl;
        return 0;
    }
};

class ProbeApp : public Application
{
    void initialize() override
    {
        addServant<Probe>("TestApp.Probe.ProxyObj");
        addServantProtocol("TestApp.Probe.ProxyObj", parse);
    }
    void destroyApp() override {}
};
}

int main(int argc, char **argv)
{
    ProbeApp app;
    app.main(argc, argv);
    app.waitForShutdown();
}
