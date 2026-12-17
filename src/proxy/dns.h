#ifndef XS_PROXY_DNS_H
#define XS_PROXY_DNS_H

/* xrt resolves outside the network workers. Poll an immutable result when
 * opening/reusing a socket, keeping at most one in-flight query per peer.
 * 1 = validated snapshot, 0 = pending, -1 = no usable result. */
static int XS_PAddress(XS_PGroup* g,XS_PBackend* e,uint64 now,xnetaddr* out)
{
	if ( !e->dns ) { *out=e->addr; return 1; }
	xrtMutexLock(e->lock);
	if ( !e->operation && now>=e->refresh ) {
		e->operation=xrtNetResolverResolve(g->resolver,e->dns,XNET_FAMILY_UNSPEC,NULL,NULL);
		if ( !e->operation ) e->refresh=now+1000;
	}
	if ( e->operation && xrtNetResolveOpState(e->operation)>=XNET_RESOLVE_RESOLVED ) {
		xnetaddrlist* result=xrtNetResolveOpResult(e->operation);
		xrtNetResolveOpDestroy(e->operation);
		e->operation=NULL;
		e->refresh=now+1000;
		if ( result ) {
			xnetaddr chosen={0};
			for ( size_t i=0;i<xrtNetAddrListCount(result);++i ) {
				xnetaddr a=*xrtNetAddrListGet(result,i);
				a.Port=e->port;
				if ( xrtNetAddrIsUnspecified(&a) || xrtNetAddrIsMulticast(&a) ||
				     xrtNetAddrIsMapped(&a) || XS_PSelf(g->gen->pServer,&a) ) continue;
				if ( !chosen.Family || a.Family==XNET_FAMILY_IPV4 ) chosen=a;
				if ( chosen.Family==XNET_FAMILY_IPV4 ) break;
			}
			xrtNetAddrListDestroy(result);
			if ( chosen.Family ) {
				e->addr=chosen;
				e->refresh=now+g->dnsMs;
				e->expire=e->refresh+g->staleMs;
			} else e->expire=0;
		}
	}
	int status=now<e->expire ? 1 : (e->operation ? 0 : -1);
	if ( status==1 ) *out=e->addr;
	xrtMutexUnlock(e->lock);
	return status;
}
#endif
