#ifndef XS_PROXY_UDP_H
#define XS_PROXY_UDP_H
#include "io.h"

/* A UDP listener and all of its connected peers have the same affinity.
 * Hash by IP so enforcing the per-source port cap needs one bucket scan. */
typedef struct XS_PDatagram XS_PDatagram;
typedef struct XS_PMap {
	XS_PGroup group;
	XS_PDatagram** buckets;
	uint32 perIp, maxPacket, rate, used[2];
	uint64 window, drops;
	bool wildcard;
} XS_PMap;

struct XS_PDatagram {
	XS_PWatch watch;
	XS_PMap* map;
	XS_PDatagram *next, **prev;
	xnetudp *listener, *socket;
	xnetaddr remote, local;
	uint64 last;
	bool closing;
};

static bool XS_PMapInit(XS_PMap* m,XS_ServerInfo* s,xvalue* options,bool wildcard)
{
	m->wildcard=wildcard;
	uint32 max=s->RecvLimit && s->RecvLimit<65507 ? (uint32)s->RecvLimit : 65507;
	return XS_PKeys(options,"endpoint max_connections max_per_ip max_datagram packets_per_second idle_timeout") &&
		XS_PTarget(&m->group,s,options,true) &&
		XS_PNumber(options,"max_per_ip",&m->perIp,32,1,65535) &&
		XS_PNumber(options,"max_datagram",&m->maxPacket,max,1,max) &&
		XS_PNumber(options,"packets_per_second",&m->rate,10000,1,10000000) &&
		XS_PNumber(options,"idle_timeout",&m->group.idleMs,30000,50,3600000) &&
		XS_PLanes(&m->group) && (m->buckets=xrtCalloc(1024,sizeof(*m->buckets)))!=NULL;
}

static bool XS_PPacket(XS_PMap* m,const xnetudpmessage* packet,unsigned direction)
{
	uint64 now=XS_IdleNow();
	if ( now-m->window>=1000 ) {
		m->window=now;
		m->used[0]=m->used[1]=0;
	}
	if ( (packet->Flags&XNET_UDP_MESSAGE_TRUNCATED) || packet->Size>m->maxPacket ||
	     m->used[direction]>=m->rate ) {
		++m->drops;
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

static void XS_PExpire(XS_PWatch* w,uint64 now)
{
	XS_PDatagram* d=(XS_PDatagram*)w;
	XS_PGroup* g=&d->map->group;
	if ( XS_GenerationIsRetired(g->gen) || now-d->last>=g->idleMs ) XS_PDatagramClose(d);
}

static void XS_PDatagramClosed(xnetudp* udp,xnetresult rc,const xerror* error,ptr data)
{
	(void)rc; (void)error;
	XS_PDatagram* d=data;
	XS_PGroup* g=&d->map->group;
	XS_PUnwatch(&d->watch);
	*d->prev=d->next;
	if ( d->next ) d->next->prev=d->prev;
	xrtNetUdpDestroy(d->listener);
	xrtNetUdpDestroy(udp);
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
	     !xrtNetAddrEqual(&msg->Remote,&m->group.endpoint.addr) || !XS_PPacket(m,msg,1) ) return;
	xnetresult rc;
	if ( m->wildcard ) {
		xnetdgramcontrol control={0};
		control.Flags=XNET_DGRAM_CONTROL_SOURCE;
		control.Source=d->local;
		control.Source.Port=0;
		rc=xrtNetUdpSendMsg(d->listener,&d->remote,&control,msg->Data,msg->Size);
	} else rc=xrtNetUdpSendTo(d->listener,&d->remote,msg->Data,msg->Size);
	if ( rc!=XNET_RESULT_OK ) ++m->drops;
}

static const xnetudpevents g_PDatagramEvents={
	NULL,XS_PDatagramReply,NULL,NULL,NULL,NULL,NULL,XS_PDatagramClosed
};

static XS_PDatagram* XS_PMapping(XS_PMap* m,xnetudp* udp,const xnetudpmessage* msg)
{
	XS_PGroup* g=&m->group;
	uint32 hash=0, count=0;
	xnetaddr local={0};
	if ( m->wildcard ) {
		if ( !(msg->Meta.Flags&XNET_DGRAM_META_DESTINATION) ) return NULL;
		local=msg->Meta.Destination;
	}
	for ( unsigned i=0;i<16;i++ ) hash=hash*31+msg->Remote.Address[i];
	XS_PDatagram** bucket=&m->buckets[hash%1024];
	for ( XS_PDatagram* d=*bucket;d;d=d->next ) {
		if ( d->remote.Family!=msg->Remote.Family || memcmp(d->remote.Address,msg->Remote.Address,16) )
			continue;
		++count;
		if ( xrtNetAddrEqual(&d->remote,&msg->Remote) &&
		     (!m->wildcard || xrtNetAddrEqual(&d->local,&local)) ) return d->closing?NULL:d;
	}
	if ( count>=m->perIp || !XS_PAdmit(&g->quota->open,g->maxOpen) ) return NULL;
	XS_PDatagram* d=xrtCalloc(1,sizeof(*d));
	if ( !d || !XS_GenerationRetain(g->gen) ) goto failed;
	d->map=m;
	d->remote=msg->Remote;
	d->local=local;
	d->listener=xrtNetUdpRef(udp);
	uint32 worker=xrtNetWorkerIndex(xrtNetUdpWorker(udp));
	if ( d->listener && XS_PWatchStart(&g->lanes[worker],&d->watch,XS_PExpire) ) {
		xnetudpconfig cfg;
		xrtNetUdpConfigInit(&cfg);
		cfg.ReceiveSize=m->maxPacket;
		cfg.ReceiveConcurrency=1;
		cfg.SendPacketLimit=64;
		cfg.SendLimit=262144;
		cfg.SendHighWater=131072;
		cfg.SendLowWater=65536;
		d->socket=xrtNetUdpConnect(g->gen->pServer->Engine,&g->endpoint.addr,worker,&cfg,
			&g_PDatagramEvents,d);
		if ( d->socket ) {
			d->prev=bucket;
			d->next=*bucket;
			if ( d->next ) d->next->prev=&d->next;
			return *bucket=d;
		}
		XS_PUnwatch(&d->watch);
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
	if ( !XS_PPacket(m,msg,0) ) return;
	XS_PDatagram* d=XS_PMapping(m,udp,msg);
	if ( !d ) { ++m->drops; return; }
	d->last=XS_IdleNow();
	if ( xrtNetUdpSend(d->socket,msg->Data,msg->Size)!=XNET_RESULT_OK ) ++m->drops;
}
#endif
