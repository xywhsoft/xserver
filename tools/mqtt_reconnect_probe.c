#include <xsbase.h>
#include <xmqtt.h>
#include <stdio.h>
#include <stdlib.h>

static void Require(bool ok, const char* step)
{
    if (!ok) {
        const xerror* error = xrtGetError();
        fprintf(stderr, "MQTT reconnect probe failed: %s\n", step);
        if (error != NULL) {
            fprintf(stderr, "%s code %d: %s\n", xrtErrorDomain(error),
                (int)xrtErrorCode(error), xrtErrorMessage(error));
        }
        exit(5);
    }
}

static xmqttclientstatus Connect(xnetengine* engine, uint64 affinity,
    const xmqttclientconfig* config, xmqttsession* session,
    const xmqttpacket* packet, ptr data, xmqttclient** client)
{
    return xmqttClientConnectSession(engine, data, affinity, config, session, packet, client)
        ? XMQTT_STATUS_OK : XMQTT_STATUS_INITIALIZATION;
}

static void Acquire(xmqttreconnect* controller, xmqttclientlease* lease, uint64 generation)
{
    const double deadline = xrtTimer() + 8;
    while (!xmqttReconnectAcquire(controller, lease)) {
        xmqttreconnectinfo info;
        Require(xmqttReconnectInfo(controller, &info) &&
            info.State < XMQTT_RECONNECT_STOPPED && xrtTimer() < deadline, "online deadline");
        xrtSleep(1);
    }
    Require(lease->Generation == generation, "connection generation");
}

static void Publish(xmqttclient* client, xbytesview payload)
{
    xmqttpacket packet;
    xfuture* completed = NULL;
    Require(xmqttPacketInit(XMQTT_PACKET_PUBLISH, &packet), "initialize PUBLISH");
    packet.Flags = 2; /* QoS 1 */
    packet.Body.Publish.Topic = XRT_STR_LITERAL("xs/reconnect");
    packet.Body.Publish.Payload = payload;
    Require(xmqttClientPublish(client, &packet, 5000, &completed) == XMQTT_ADMISSION_ACCEPTED,
        "QoS 1 publish admission");
    Require(xrtFutureWaitFor(completed, 5000) == XWAIT_OK, "PUBACK deadline");
    const xmqttwriteresult* result = xrtFutureValue(completed);
    Require(result != NULL && result->Status == XMQTT_STATUS_OK && result->Puback != NULL &&
        result->Identifier != 0 && result->Reason == 0, "QoS 1 PUBACK result");
    xrtFutureDestroy(completed);
}

void ServiceInit(XS_HostInfo* host)
{
    int64 port = 0;
    xnetaddr address;
    Require(xrtValueGetInt(xrtValueObjectGet(host->Server->Custom, XRT_STR_LITERAL("peer_port")),
        &port) && port > 0 && port <= 65535, "fixture TCP port");
    Require(xrtNetAddrParse(&address, "127.0.0.1", (uint16)port), "fixture address");

    xtaskpoolconfig poolConfig = {1, 8, 0};
    xtaskpool* pool = xrtTaskPoolCreate(&poolConfig);
    Require(pool != NULL, "cleanup pool");
    xmqttreconnectconfig config;
    Require(xmqttReconnectConfigInit(&config), "reconnect config");
    config.Factory = Connect;
    config.FactoryData = &address;
    config.InitialDelay = 10;
    config.MaxDelay = 50;
    config.JitterPermille = 0;
    config.MaxAttempts = 4;
    config.RecoveryTimeout = 5000;

    xmqttpacket packet;
    Require(xmqttPacketInit(XMQTT_PACKET_CONNECT, &packet), "initialize CONNECT");
    packet.Body.Connect.ClientId = XRT_STR_LITERAL("xs-reconnect-probe");
    packet.Body.Connect.CleanStart = true;
    xmqttreconnect* controller = NULL;
    Require(xmqttReconnectCreate(host->Server->Engine, pool, 0, &config, &packet, &controller),
        "start controller on XS engine");

    xmqttclientlease lease = {0};
    Acquire(controller, &lease, 1);
    Publish(lease.Client, XRT_BYTES_LITERAL("first"));
    Require(xmqttClientWaitFor(lease.Client, 5000) == XWAIT_OK, "peer disconnect");
    Require(xmqttReconnectRelease(&lease), "release retired client");
    Acquire(controller, &lease, 2);
    Publish(lease.Client, XRT_BYTES_LITERAL("second"));
    Require(xmqttReconnectRelease(&lease), "release replacement client");

    Require(xmqttReconnectClose(controller) && xmqttReconnectWaitFor(controller, 5000) == XWAIT_OK &&
        xmqttReconnectDestroy(controller), "retire reconnect controller");
    Require(xrtTaskPoolClose(pool) && xrtTaskPoolWaitFor(pool, 5000) == XWAIT_OK &&
        xrtTaskPoolDestroy(pool), "retire cleanup pool");
    puts("PASS MQTT 5 QoS 1 publish, reconnect generation, and controller retirement");
    exit(0);
}
