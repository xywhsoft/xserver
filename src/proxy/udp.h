#ifndef XS_PROXY_UDP_H
#define XS_PROXY_UDP_H
#include "io.h"

/* A UDP listener and all of its connected peers have the same affinity.
 * Hash by IP so enforcing the per-source port cap needs one bucket scan. */
typedef struct XS_PDatagram XS_PDatagram;
typedef struct XS_PMap {
	XS_PGroup group;
	XS_PLane lane;
	XS_PDatagram** buckets;
	uint32 perIp, maxPacket, rate, used[2];
	uint64 window;
	bool wildcard;
} XS_PMap;

/* Only the interval between expiry and the asynchronous Close callback
 * needs a local queue. Keep the same bounds as the connected UDP sender. */
#define XS_P_UDP_PACKETS 64u
#define XS_P_UDP_BYTES 262144u

typedef struct XS_PQueuedDatagram {
	struct XS_PQueuedDatagram* next;
	size_t size;
	unsigned char payload[];
} XS_PQueuedDatagram;

struct XS_PDatagram {
	XS_PWatch watch;
	XS_PMap* map;
	XS_PDatagram *next, **prev;
	xnetudp *listener, *socket;
	xnetaddr remote, local;
	uint64 last;
	XS_PQueuedDatagram *head, *tail;
	uint32 packets, bytes;
	bool closing;
};

static bool XS_PMapInit(XS_PMap* m,XS_ServerInfo* s,xvalue* options,bool wildcard)
{
	m->wildcard=wildcard;
	m->lane.group=&m->group;
	uint32 max=s->RecvLimit && s->RecvLimit<65507 ? (uint32)s->RecvLimit : 65507;
	return XS_ConfigKeys(options,"endpoint max_connections max_per_ip max_datagram packets_per_second idle_timeout") &&
		XS_PTarget(&m->group,s,options,true) &&
		XS_PNumber(options,"max_per_ip",&m->perIp,32,1,65535) &&
		XS_PNumber(options,"max_datagram",&m->maxPacket,max,1,max) &&
		XS_PNumber(options,"packets_per_second",&m->rate,10000,1,10000000) &&
		XS_PNumber(options,"idle_timeout",&m->group.idleMs,30000,50,3600000) &&
		(m->buckets=xrtCalloc(1024,sizeof(*m->buckets)))!=NULL;
}

static bool XS_PPacket(XS_PMap* m,const xnetudpmessage* packet,unsigned direction,uint64 now)
{
	if ( now-m->window>=1000 ) {
		m->window=now;
		m->used[0]=m->used[1]=0;
	}
	if ( (packet->Flags&XNET_UDP_MESSAGE_TRUNCATED) || packet->Size>m->maxPacket ||
	     m->used[direction]>=m->rate ) {
		return false;
	}
	++m->used[direction];
	return true;
}

static void XS_PDatagramClose(XS_PDatagram* d)
{
	if ( d->closing ) return;
	d->closing=true;
	XS_PUnwatch(&d->watch);
	xrtNetUdpClose(d->socket);
}

static bool XS_PDatagramExpired(XS_PDatagram* d,uint64 now)
{
	return now>=d->last && now-d->last>=d->map->group.idleMs;
}

static void XS_PExpire(XS_PWatch* w,uint64 now)
{
	XS_PDatagram* d=(XS_PDatagram*)w;
	XS_PGroup* g=&d->map->group;
	if ( XS_GenerationIsRetired(g->gen) || XS_PDatagramExpired(d,now) ) XS_PDatagramClose(d);
}

static bool XS_PDatagramOpen(XS_PDatagram* d);

static void XS_PDatagramFlush(XS_PDatagram* d,xnetudp* socket)
{
	while ( d->head ) {
		XS_PQueuedDatagram* item=d->head;
		d->head=item->next;
		if ( socket ) (void)xrtNetUdpSend(socket,item->payload,item->size);
		xrtFree(item);
	}
	d->tail=NULL;
	d->packets=d->bytes=0;
}

static void XS_PDatagramClosed(xnetudp* udp,xnetresult rc,const xerror* error,ptr data)
{
	(void)rc; (void)error;
	XS_PDatagram* d=data;
	XS_PGroup* g=&d->map->group;
	XS_PUnwatch(&d->watch);
	xrtNetUdpDestroy(udp);
	d->socket=NULL;
	/* A renewal keeps the mapping's listener, generation and quota. Open
	 * its replacement only after the old socket reached its terminal state. */
	if ( d->head ) {
		if ( !XS_GenerationIsRetired(g->gen) && !XS_PDatagramExpired(d,XS_IdleNow()) &&
		     xrtNetUdpState(d->listener)==XNET_UDP_OPEN && XS_PDatagramOpen(d) )
			d->closing=false;
		XS_PDatagramFlush(d,d->socket);
		if ( d->socket ) return;
	}
	*d->prev=d->next;
	if ( d->next ) d->next->prev=d->prev;
	xrtNetUdpDestroy(d->listener);
	xrtFree(d);
	xrtAtomic32FetchSub(&g->quota->open,1,XMEMORY_RELEASE);
	XS_GenerationRelease(g->gen);
}

static void XS_PDatagramReply(xnetudp* udp,const xnetudpmessage* msg,ptr data)
{
	(void)udp;
	XS_PDatagram* d=data;
	XS_PMap* m=d->map;
	if ( d->closing || XS_GenerationIsRetired(m->group.gen) ||
	     !xrtNetAddrEqual(&msg->Remote,&m->group.endpoint.addr) ) return;
	uint64 now=XS_IdleNow();
	if ( XS_PDatagramExpired(d,now) ) {
		XS_PDatagramClose(d);
		return;
	}
	if ( !XS_PPacket(m,msg,1,now) ) return;
	if ( m->wildcard ) {
		xnetdgramcontrol control={0};
		control.Flags=XNET_DGRAM_CONTROL_SOURCE;
		control.Source=d->local;
		control.Source.Port=0;
		(void)xrtNetUdpSendMsg(d->listener,&d->remote,&control,msg->Data,msg->Size);
	} else (void)xrtNetUdpSendTo(d->listener,&d->remote,msg->Data,msg->Size);
}

static const xnetudpevents g_PDatagramEvents={
	NULL,XS_PDatagramReply,NULL,NULL,NULL,NULL,NULL,XS_PDatagramClosed
};

static bool XS_PDatagramOpen(XS_PDatagram* d)
{
	XS_PGroup* g=&d->map->group;
	XS_PLane* lane=&d->map->lane;
	lane->index=xrtNetWorkerIndex(xrtNetUdpWorker(d->listener));
	if ( !XS_PWatchStart(lane,&d->watch,XS_PExpire) ) return false;
	xnetudpconfig cfg;
	xrtNetUdpConfigInit(&cfg);
	cfg.ReceiveSize=d->map->maxPacket;
	cfg.ReceiveConcurrency=1;
	cfg.SendPacketLimit=XS_P_UDP_PACKETS;
	cfg.SendLimit=XS_P_UDP_BYTES;
	cfg.SendHighWater=cfg.SendLimit/2;
	cfg.SendLowWater=cfg.SendLimit/4;
	d->socket=xrtNetUdpConnect(g->gen->pServer->Engine,&g->endpoint.addr,lane->index,&cfg,
		&g_PDatagramEvents,d);
	if ( d->socket ) return true;
	XS_PUnwatch(&d->watch);
	return false;
}

static XS_PDatagram* XS_PMapping(XS_PMap* m,xnetudp* udp,const xnetudpmessage* msg,uint64 now)
{
	XS_PGroup* g=&m->group;
	uint32 hash=0, count=0;
	xnetaddr local={0};
	if ( m->wildcard ) {
		if ( !(msg->Meta.Flags&XNET_DGRAM_META_DESTINATION) ) return NULL;
		local=msg->Meta.Destination;
	}
	bool ipv4=msg->Remote.Family==XNET_FAMILY_IPV4;
	unsigned bytes=ipv4 ? 4 : 16;
	for ( unsigned i=0;i<bytes;i++ ) hash=hash*31+msg->Remote.Address[i];
	XS_PDatagram** bucket=&m->buckets[hash%1024];
	for ( XS_PDatagram* d=*bucket;d;d=d->next ) {
		if ( d->remote.Family!=msg->Remote.Family || memcmp(d->remote.Address,msg->Remote.Address,16) )
			continue;
		/* The quota groups all ports and scopes for this address. */
		++count;
		if ( d->remote.Port==msg->Remote.Port &&
		     (ipv4 || (msg->Remote.Family==XNET_FAMILY_IPV6 && d->remote.Scope==msg->Remote.Scope)) &&
		     (!m->wildcard || xrtNetAddrEqual(&d->local,&local)) ) return d;
	}
	if ( count>=m->perIp || !XS_PAdmit(&g->quota->open,g->maxOpen) ) return NULL;
	XS_PDatagram* d=xrtCalloc(1,sizeof(*d));
	if ( !d || !XS_GenerationRetain(g->gen) ) goto failed;
	d->map=m;
	d->last=now;
	d->remote=msg->Remote;
	d->local=local;
	d->listener=xrtNetUdpRef(udp);
	if ( d->listener && XS_PDatagramOpen(d) ) {
		d->prev=bucket;
		d->next=*bucket;
		if ( d->next ) d->next->prev=&d->next;
		return *bucket=d;
	}
	if ( d->listener ) xrtNetUdpDestroy(d->listener);
	XS_GenerationRelease(g->gen);
failed:
	xrtFree(d);
	xrtAtomic32FetchSub(&g->quota->open,1,XMEMORY_RELEASE);
	return NULL;
}

static void XS_PDatagramSend(XS_PMap* m,xnetudp* udp,const xnetudpmessage* msg)
{
	uint64 now=XS_IdleNow();
	if ( !XS_PPacket(m,msg,0,now) ) return;
	XS_PDatagram* d=XS_PMapping(m,udp,msg,now);
	if ( !d ) return;
	if ( !d->closing && !XS_PDatagramExpired(d,now) ) {
		d->last=now;
		(void)xrtNetUdpSend(d->socket,msg->Data,msg->Size);
		return;
	}
	/* The packet belongs to a new mapping, never the expired socket.
	 * Copy before returning from Receive. Close may run synchronously. */
	if ( d->head && XS_PDatagramExpired(d,now) ) XS_PDatagramFlush(d,NULL);
	if ( d->packets>=XS_P_UDP_PACKETS || msg->Size>XS_P_UDP_BYTES-d->bytes ) return;
	XS_PQueuedDatagram* item=xrtMalloc(sizeof(*item)+msg->Size);
	if ( !item ) return;
	item->next=NULL;
	item->size=msg->Size;
	if ( msg->Size ) memcpy(item->payload,msg->Data,msg->Size);
	if ( d->tail ) d->tail->next=item;
	else d->head=item;
	d->tail=item;
	++d->packets;
	d->bytes+=(uint32)msg->Size;
	d->last=now;
	XS_PDatagramClose(d);
}
#endif
