#ifndef XS_PROXY_BACKEND_H
#define XS_PROXY_BACKEND_H

typedef struct XS_PBackend {
	xnetaddr addr;
	xstrview url, host;
	bool tls;
	xatomic64 failedUntil;
	str dns;
	uint16 port;
	xnetresolveop* operation;
	xmutex* lock;
	uint64 refresh, expire;
} XS_PBackend;

/* Reduce the shared ticket once. Advancing the raw 32-bit ticket during
 * a search can revisit a peer on wrap and omit the only healthy one. */
static XS_PBackend* XS_PNextPeer(XS_PBackend* peers, uint32 count, unsigned* next, uint64 now)
{
	unsigned index=*next%count;
	for ( unsigned i=0;i<count;++i ) {
		XS_PBackend* peer=&peers[index];
		if ( ++index==count ) index=0;
		if ( xrtAtomic64Load(&peer->failedUntil,XMEMORY_ACQUIRE)<=now ) {
			*next=index;
			return peer;
		}
	}
	return NULL;
}

#endif
