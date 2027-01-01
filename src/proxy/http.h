#ifndef XS_PROXY_HTTP_H
#define XS_PROXY_HTTP_H

#ifndef _WIN32
#include <poll.h>
#endif

#include "http_fields.h"
#include "response_head.h"
#include "dns.h"

typedef enum { XS_P_WAIT_NONE, XS_P_WAIT_DNS, XS_P_WAIT_SLOT } XS_PWaitKind;
typedef struct XS_PTx XS_PTx;
typedef struct XS_PLink {
	XS_PWatch watch;
	struct XS_PLink *next, **prev;
	XS_PGroup* group;
	XS_PLane* wakeOnClose; /* same generation, pinned by this link */
	XS_PBackend* peer;
	XS_PWire wire;
	xnetaddr address;
	XS_PTx* tx;
	uint64 expires, turnEnd, sample;
	unsigned site, refs, served;
	bool connected, eof, closed, paused, trimClaimed, handoff;
} XS_PLink;

struct XS_PTx {
	XS_PWatch watch;
	XS_HttpRecord* client;
	XS_PTx *waitNext, **waitPrev;
	XS_PLink* link;
	XS_PBackend* peer;
	unsigned next, attempts;
	bool wrote, reused, downstreamError;
	enum { XS_P_DRAIN_NONE, XS_P_DRAIN_RESPONSE, XS_P_DRAIN_FAILURE } draining;
	XS_PWaitKind waitFor;
	int status;
	uint64 created, acquired, first, uploaded, downloaded;
	XS_POutput request, response;
	XS_PHeadScan headScan;
	xhttp1bodyplan plan;
	xhttp1body reader;
	uint64 start, lastRead, lastUpload, lastWrite;
	size_t queuedDown, queuedUp, watchBytes;
	int error;
	bool waiting, driving, again, sent, received, committed;
	bool tunnel, requestDone, responseDone, closeClient, closeBackend;
	uint8 resetTicks;
};

/* An early final response ends the upload without setting sent. */
static bool XS_PUploading(const XS_PTx* t)
{
	return !t->sent && !t->received;
}

#include "stats.h"

static void XS_PDrive(XS_PTx* t);
static void XS_PReclaim(xnetworker* worker, ptr data);
static void XS_PIdle(XS_PWatch* w, uint64 now);

/* Post the lane, never a transaction pointer. A waiting client can disappear
 * or time out before the worker runs the task. The clock remains a fallback. */
static void XS_PWakeHead(xnetworker* worker, ptr data)
{
	(void)worker;
	XS_PLane* l=data;
	if ( l->waitHead ) XS_PDrive(l->waitHead);
	else if ( l->idle ) XS_PIdle(&l->idle->watch,XS_IdleNow());
	XS_GenerationRelease(l->group->gen);
}

/* Takes one generation reference. A pending post already owns its own. */
static void XS_PPostWake(XS_PLane* l)
{
	XS_ServerGeneration* gen=l->group->gen;
	if ( xrtNetPostPending(&l->wake) ||
	     !xrtNetPost(xrtNetEngineWorker(gen->pServer->Engine,l->index),&l->wake,XS_PWakeHead,l) )
		XS_GenerationRelease(gen);
}

static void XS_PWake(XS_PLane* l)
{
	if ( l->waitHead && XS_GenerationRetain(l->group->gen) ) XS_PPostWake(l);
}

/* A FIFO behind a busy local link can use a naturally freed slot long
 * before it should ask another worker to close a reusable connection.
 * Keep a separate ring for that fallback, once per nonempty FIFO. Each
 * member has a live transaction pinning its generation until removal. */
static void XS_PStandby(XS_PLane* l, bool join)
{
	if ( l->group->maxOpen==1 ) return;
	XS_PQuota* q=l->group->quota;
	XS_PLane* next=NULL;
	xrtSpinLock(&q->readyLock);
	if ( join ) {
		if ( !q->standby ) {
			l->standbyNext=l->standbyPrev=l;
			q->standby=l;
		} else {
			l->standbyNext=q->standby;
			l->standbyPrev=q->standby->standbyPrev;
			l->standbyPrev->standbyNext=l;
			q->standby->standbyPrev=l;
		}
	} else {
		if ( q->standby==l ) q->standby=l->standbyNext==l ? NULL : l->standbyNext;
		l->standbyPrev->standbyNext=l->standbyNext;
		l->standbyNext->standbyPrev=l->standbyPrev;
		l->standbyNext=l->standbyPrev=NULL;
		if ( q->standbyTurn==l ) {
			/* A cancelled FIFO or a local reuse can beat the post.
			 * Pass on only the unexpired remainder of this turn. */
			if ( q->standby && XS_IdleNow()<q->turnUntil &&
			     xrtAtomic32Load(&q->open,XMEMORY_ACQUIRE)<q->standby->group->maxOpen &&
			     XS_GenerationRetain(q->standby->group->gen) ) next=q->standby;
			else q->turnUntil=0;
			q->standbyTurn=next;
		}
	}
	xrtSpinUnlock(&q->readyLock);
	if ( next ) XS_PPostWake(next);
}

/* Lanes without an upstream, with a delayed head or with an idle peer
 * can request capacity. The ring shares no transactions or sockets.
 * Only the owner changes membership. The lock protects the ring links,
 * and is always released before any network operation or task submission. */
static void XS_PJoinReady(XS_PLane* l)
{
	if ( l->registered ) return;
	l->registered=true;
	l->resumeUntil=0;
	/* Publish the deadline, never a pointer to a remote transaction.
	 * A first-slot request or an idle-owner hint needs no grace. */
	l->stalledDeadline=l->opened && l->waitHead && !l->idleOwner ?
		l->waitHead->start+l->group->waitMs : 0;
	XS_PQuota* q=l->group->quota;
	xrtSpinLock(&q->readyLock);
	if ( !q->ready ) {
		l->readyNext=l->readyPrev=l;
		q->ready=l;
	} else {
		l->readyNext=q->ready;
		l->readyPrev=q->ready->readyPrev;
		l->readyPrev->readyNext=l;
		q->ready->readyPrev=l;
	}
	xrtAtomic32FetchAdd(&q->readyCount,1,XMEMORY_RELEASE);
	xrtSpinUnlock(&q->readyLock);
}

/* The posted task holds only the generation and the requesting lane.
 * The owner rechecks the shortage on its worker before touching any link. */
static void XS_PRequestReclaim(XS_PLane* l)
{
	XS_PGroup* g=l->group;
	XS_PPool* pools=g->config->pools;
	if ( !pools || !xrtAtomic64Load(&g_XS_StreamShortage,XMEMORY_RELAXED) ) return;
	xnetengine* engine=g->gen->pServer->Engine;
	uint32 n=xrtNetEngineWorkerCount(engine);
	for ( uint32 step=1;step<n;++step ) {
		uint32 i=(l->index+step)%n;
		XS_PPool* pool=&pools[i];
		if ( !xrtAtomic32Load(&pool->idleGroups,XMEMORY_RELAXED) ) continue;
		if ( !xrtNetPostPending(&pool->reclaim) && XS_GenerationRetain(g->gen) &&
		     !xrtNetPost(xrtNetEngineWorker(engine,i),&pool->reclaim,XS_PReclaim,l) )
			XS_GenerationRelease(g->gen);
		break;
	}
}

/* On new demand, nudge one idle owner in this generation.
 * Only its own worker can inspect the list and decide whether to evict. */
static void XS_PRequestIdle(XS_PLane* l, bool sweep)
{
	XS_PGroup* g=l->group;
	if ( sweep && (l->registered || !l->opened || l->opened>=g->maxOpen || !g->maxIdle) ) return;
	if ( xrtAtomic32Load(&g->quota->open,XMEMORY_ACQUIRE)<g->maxOpen ) {
		if ( !sweep ) XS_PRequestReclaim(l);
		return;
	}
	if ( !g->maxIdle ) return;
	/* A no-queue pool never caches its last slot. Avoid rescanning all
	 * workers for each rejection while another request is outstanding. */
	if ( !g->maxWait && (g->maxOpen==1 || xrtAtomic32Load(&g->quota->trimRequested,XMEMORY_ACQUIRE)) ) return;
	uint32 n=xrtNetEngineWorkerCount(g->gen->pServer->Engine);
	if ( n<2 ) return;
	/* Scan once per burst. A peer may become idle later, so a progressing
	 * queue checks one peer per sweep, rotating after each miss. */
	uint32 step=1, end=n;
	if ( sweep && l->idleProbe ) {
		step=l->idleProbe;
		end=step+1;
	}
	if ( g->maxWait ) l->idleProbe=end<n ? end : 1;
	for ( ;step<end;++step ) {
		XS_PLane* owner=&g->lanes[(l->index+step)%n];
		if ( !xrtAtomic32Load(&owner->cached,XMEMORY_RELAXED) ) continue;
		if ( g->maxWait ) {
			l->idleOwner=owner;
			XS_PJoinReady(l);
		} else xrtAtomic32Store(&g->quota->trimRequested,1,XMEMORY_RELEASE);
		if ( XS_GenerationRetain(g->gen) ) XS_PPostWake(owner);
		break;
	}
}

/* The caller holds readyLock. A grant and removal of the corresponding
 * demand must be visible together to workers considering an eviction. */
static void XS_PUnlinkReady(XS_PLane* l)
{
	XS_PQuota* q=l->group->quota;
	if ( q->ready==l ) q->ready=l->readyNext==l ? NULL : l->readyNext;
	l->readyPrev->readyNext=l->readyNext;
	l->readyNext->readyPrev=l->readyPrev;
	l->readyPrev=l->readyNext=NULL;
	l->registered=false;
	l->idleOwner=NULL;
	xrtAtomic32FetchSub(&q->readyCount,1,XMEMORY_RELEASE);
}

static void XS_PLeaveReady(XS_PLane* l)
{
	if ( !l->registered ) return;
	XS_PQuota* q=l->group->quota;
	XS_PLane* next=NULL;
	xrtSpinLock(&q->readyLock);
	bool head=q->ready==l;
	XS_PUnlinkReady(l);
	if ( head && !q->standbyTurn ) {
		/* A cancelled or expired head must not strand its unclaimed turn. */
		if ( q->turnUntil && q->ready &&
		     xrtAtomic32Load(&q->open,XMEMORY_ACQUIRE)<q->ready->group->maxOpen &&
		     XS_GenerationRetain(q->ready->group->gen) ) next=q->ready;
		else q->turnUntil=0;
	}
	xrtSpinUnlock(&q->readyLock);
	if ( next ) XS_PPostWake(next);
}

/* A backend close frees the same slot as an explicit handoff. Publish
 * the refund and the waiter's turn together when demand is visible.
 * Recheck after an unlocked refund for arrivals racing the fast path. */
static void XS_PRefundLink(XS_PLink* p)
{
	XS_PLane* owner=p->watch.lane;
	XS_PGroup* g=p->group;
	XS_PQuota* q=g->quota;
	if ( !owner->opened && owner->waitHead ) XS_PJoinReady(owner);
	bool single=g->maxOpen==1 && g->maxWait;
	/* The owner can resume its own FIFO without a cross-worker post.
	 * An explicit transfer already has a recipient. */
	bool fallback=!owner->waitHead && !p->wakeOnClose;
	xatomic32* interest=fallback ? &q->waiting : &q->readyCount;
	bool locked=single || p->handoff || owner->registered || xrtAtomic32Load(interest,XMEMORY_ACQUIRE);
	XS_PLane* l=NULL;
	if ( locked ) xrtSpinLock(&q->readyLock);
	if ( !owner->opened && owner->registered ) owner->stalledDeadline=0;
	uint32 before=XS_PRelease(g,p->trimClaimed);
	if ( p->handoff ) --q->handingOff;
	if ( locked || xrtAtomic32Load(interest,XMEMORY_ACQUIRE) ) {
		if ( !locked ) xrtSpinLock(&q->readyLock);
		l=q->ready;
		if ( l ) {
			if ( l==owner ) l=l->readyNext;
			q->ready=l->group->maxOpen==1 ? l : l->readyNext;
		} else if ( fallback && q->standby ) {
			l=q->standby;
			q->standby=l->standbyNext;
		}
		if ( l && !XS_GenerationRetain(l->group->gen) ) l=NULL;
		/* Generations can have different caps. Only the transition from
		 * full to available for this waiter starts a turn. Further refunds
		 * leave spare slots usable and must not extend the deadline. */
		if ( l && before==l->group->maxOpen ) {
			q->standbyTurn=q->ready ? NULL : l;
			q->turnUntil=XS_IdleNow()+XS_PROXY_TICK_MS;
		}
		xrtSpinUnlock(&q->readyLock);
	}
	if ( l ) XS_PPostWake(l);
	/* A busy donor should not race the peer it is about to wake.
	 * Process-budget reclamation still needs the normal local wake. */
	else if ( !p->wakeOnClose || p->trimClaimed ) XS_PWake(owner);
}

static XS_PAdmission XS_PReserveHttp(XS_PLane* l, uint64 now)
{
	XS_PGroup* g=l->group;
	bool single=g->maxOpen==1 && g->maxWait;
	XS_PQuota* q=g->quota;
	if ( !single && (!g->maxWait || !xrtAtomic32Load(&q->waiting,XMEMORY_ACQUIRE)) )
		return XS_PReserve(g);
	if ( xrtAtomic32Load(&q->open,XMEMORY_ACQUIRE)>=g->maxOpen ) return XS_P_GROUP_FULL;
	xrtSpinLock(&q->readyLock);
	XS_PAdmission result=XS_P_GROUP_FULL;
	/* A new arrival can register after missing a standby turn. Keep
	 * that turn with the notified FIFO until it drains or times out.
	 * Other free slots remain available to competing dials. */
	bool eligible=q->standbyTurn ? q->standbyTurn==l : (single ? q->ready==l : l->registered);
	uint32 limit=g->maxOpen;
	if ( !eligible && now<q->turnUntil ) --limit;
	if ( XS_PAdmit(&q->open,limit) ) {
		result=XS_PReserveStream(g);
		if ( eligible || now>=q->turnUntil ) {
			q->standbyTurn=NULL;
			q->turnUntil=0;
		}
		if ( result==XS_P_GRANTED && l->registered ) XS_PUnlinkReady(l);
	}
	xrtSpinUnlock(&q->readyLock);
	return result;
}

/* Queue drain or a change in slot ownership invalidates both samples. */
static void XS_PResetBacklog(XS_PLane* l)
{
	XS_PClearReturns(&l->returns);
	l->productive=0;
	if ( xrtAtomic64Load(&l->backlog,XMEMORY_RELAXED) )
		xrtAtomic64Store(&l->backlog,0,XMEMORY_RELAXED);
}

static void XS_PUnqueue(XS_PTx* t)
{
	if ( !t->waitPrev ) return;
	XS_PLane* l=t->watch.lane;
	bool first=l->waitHead==t;
	*t->waitPrev=t->waitNext;
	if ( t->waitNext ) t->waitNext->waitPrev=t->waitPrev;
	else l->waitTail=t->waitPrev;
	t->waitPrev=NULL;
	t->waitNext=NULL;
	--l->queued;
	if ( !l->queued ) {
		XS_PStandby(l,false);
		l->resumeUntil=0;
		XS_PResetBacklog(l);
	}
	if ( first ) {
		/* A local reuse can beat the idle owner's wake. Keep its request
		 * while both the backlog and the idle hint still exist. */
		if ( !l->waitHead ) XS_PLeaveReady(l);
		else if ( !l->opened ) XS_PJoinReady(l);
		else if ( !l->idleOwner || !xrtAtomic32Load(&l->idleOwner->cached,XMEMORY_RELAXED) )
			XS_PLeaveReady(l);
		XS_PWake(l);
	}
}

/* DNS and capacity share the admission budget. Only resolved requests
 * enter the worker's FIFO, so a slow lookup cannot block other peers. */
static int XS_PWait(XS_PTx* t, XS_PWaitKind kind, uint64 now)
{
	XS_PLane* l=t->watch.lane;
	XS_PGroup* g=l->group;
	if ( t->waiting && t->waitFor==kind ) return 0;
	t->waitFor=kind;
	if ( !t->waiting && !XS_PAdmit(&g->quota->waiting,g->maxWait) ) return 503;
	t->waiting=true;
	t->start=now;
	if ( kind==XS_P_WAIT_DNS ) XS_PUnqueue(t);
	else {
		if ( !l->opened ) XS_PJoinReady(l);
		if ( !l->queued ) {
			l->queuedSince=now;
			XS_PStandby(l,true);
		}
		++l->queued;
		t->waitPrev=l->waitTail;
		*l->waitTail=t;
		l->waitTail=&t->waitNext;
		if ( l->waitHead==t ) {
			/* A burst may reach one worker just before its peers. Let a
			 * recent local grant serve it before taking a warm peer link.
			 * A full sweep of waiting plus timer alignment can take two
			 * ticks. Defer only when that fits in half the queue budget. */
			l->idleProbe=0;
			if ( !l->opened || !g->maxIdle || g->waitMs<4*XS_PROXY_TICK_MS ||
			     now>=l->lastGrant+XS_PROXY_TICK_MS ||
			     xrtAtomic32Load(&g->quota->open,XMEMORY_ACQUIRE)<g->maxOpen )
				XS_PRequestIdle(l,false);
		}
	}
	return 0;
}

static void XS_PLeaveWait(XS_PTx* t)
{
	if ( !t->waiting ) return;
	XS_PUnqueue(t);
	xrtAtomic32FetchSub(&t->watch.lane->group->quota->waiting,1,XMEMORY_RELEASE);
	t->waiting=false;
}

static XS_PWire XS_PClient(XS_HttpRecord* r)
{
	return (XS_PWire){r->tReg.pTcp,r->tReg.pTls};
}

static void XS_PLinkRelease(XS_PLink* p)
{
	if ( --p->refs ) return;
	XS_PDrop(p->wire);
	XS_GenerationRelease(p->group->gen);
	xrtFree(p);
}

/* The owner is the sole writer. Publish changes to the aggregate hint
 * only when the group gains its first or loses its last idle link. */
static void XS_PSetCached(XS_PLane* l, uint32 before, uint32 after)
{
	xrtAtomic32Store(&l->cached,after,XMEMORY_RELAXED);
	XS_PPool* pools=l->group->config->pools;
	if ( pools && (!before || !after) ) {
		xatomic32* idle=&pools[l->index].idleGroups;
		uint32 count=xrtAtomic32Load(idle,XMEMORY_RELAXED);
		xrtAtomic32Store(idle,after ? count+1 : count-1,XMEMORY_RELAXED);
	}
}

static void XS_PUncache(XS_PLink* p)
{
	if ( !p->prev ) return;
	*p->prev=p->next;
	if ( p->next ) p->next->prev=p->prev;
	p->prev=NULL;
	uint32 cached=xrtAtomic32Load(&p->watch.lane->cached,XMEMORY_RELAXED);
	XS_PSetCached(p->watch.lane,cached,cached-1);
	XS_PUnwatch(&p->watch);
}

static uint32 XS_PDemand(XS_PGroup* g)
{
	XS_PQuota* q=g->quota;
	uint32 ready=xrtAtomic32Load(&q->readyCount,XMEMORY_ACQUIRE);
	/* With no FIFO, coalesce rejections into one outstanding request. */
	if ( !g->maxWait && xrtAtomic32Load(&q->trimRequested,XMEMORY_ACQUIRE) ) ++ready;
	return ready;
}

/* Skip the lock when nobody else needs a slot. A positive hint may be
 * stale by the time the pool is full again, so recheck it against grants
 * and in-flight closes under the same lock. Never close under that lock. */
static bool XS_PYieldSlot(XS_PLink* p, uint64 now)
{
	XS_PGroup* g=p->group;
	XS_PQuota* q=g->quota;
	XS_PLane* l=p->watch.lane;
	uint32 self=l->registered ? 1u : 0u;
	if ( XS_PDemand(g)<=self ) return false;
	xrtSpinLock(&q->readyLock);
	bool give=XS_PDemand(g)>self+q->handingOff &&
		xrtAtomic32Load(&q->open,XMEMORY_ACQUIRE)>=g->maxOpen;
	/* Two stalled queues can resume together. Let the first returning
	 * links serve their local queues for at most one sweep, so both
	 * workers can withdraw their extra demand before we close a link.
	 * Never delay a worker with no upstream or an imminent deadline. */
	if ( give && l->waitHead && g->maxIdle && q->ready &&
	     ((self && l->stalledDeadline) || now<l->resumeUntil) ) {
		XS_PLane* peer=q->ready==l ? l->readyNext : q->ready;
		if ( peer->stalledDeadline>now+XS_PROXY_TICK_MS ) {
			if ( !l->resumeUntil ) l->resumeUntil=now+XS_PROXY_TICK_MS;
			if ( now<l->resumeUntil ) give=false;
		}
	}
	if ( give ) {
		++q->handingOff;
		p->handoff=true;
	}
	xrtSpinUnlock(&q->readyLock);
	return give;
}

static void XS_PIdle(XS_PWatch* w, uint64 now)
{
	XS_PLink* p=(XS_PLink*)w;
	if ( xrtAtomic64Load(&g_XS_StreamShortage,XMEMORY_RELAXED) )
		p->trimClaimed=XS_StreamCoverShortage(XS_PBufferCost(p->group));
	if ( p->trimClaimed || now>=p->expires || XS_GenerationIsRetired(p->group->gen) ||
	     (!w->lane->waitHead && XS_PYieldSlot(p,now)) ) {
		XS_PUncache(p);
		XS_PAbort(p->wire);
	}
}

/* Fast local checkouts can keep an uneven split of a full pool forever.
 * Sample only sustained FIFOs. Keep short bursts and tight budgets on the
 * normal idle/stall path. Only the queue owner inspects live transactions. */
static void XS_PSampleBacklog(XS_PLane* l, uint64 now)
{
	XS_PGroup* g=l->group;
	if ( g->maxOpen<4 || !g->maxIdle || g->waitMs<4*XS_PROXY_TICK_MS ||
	     now<l->queuedSince+XS_PROXY_TICK_MS ) return;
	uint64 load=0;
	bool full=xrtAtomic32Load(&g->quota->open,XMEMORY_ACQUIRE)>=g->maxOpen;
	if ( full && l->opened && 2*l->opened+2<=g->maxOpen && l->queued>=l->opened && !l->idle )
		load=((uint64)l->opened<<32)|l->queued;
	xrtAtomic64Store(&l->backlog,load,XMEMORY_RELAXED);
	/* A tunnel, pending handshake or slow response occupies a slot
	 * without serving the FIFO. Only count distinct reusable links
	 * that actually returned during the observation interval. */
	if ( l->opened<3 ) return;
	if ( full ) l->productive=XS_PSampleReturns(&l->returns);
	else {
		l->productive=0;
		XS_PClearReturns(&l->returns);
	}
}

/* Inspect at most one peer per sweep. Only move a slot when the peer
 * would still have at least as much queued work per slot after the move.
 * Claim its sample once, even if several donors finish simultaneously. */
static bool XS_PShareSlot(XS_PLink* p)
{
	XS_PLane* l=p->watch.lane;
	XS_PGroup* g=l->group;
	unsigned productive=l->productive;
	l->productive=0;
	if ( l->idle || XS_PDemand(g) ||
	     xrtAtomic32Load(&g->quota->open,XMEMORY_ACQUIRE)<g->maxOpen ) return false;
	uint32 n=xrtNetEngineWorkerCount(g->gen->pServer->Engine);
	if ( n<2 ) return false;
	if ( ++l->shareProbe>=n ) l->shareProbe=1;
	XS_PLane* peer=&g->lanes[(l->index+l->shareProbe)%n];
	uint64 load=xrtAtomic64Load(&peer->backlog,XMEMORY_RELAXED);
	uint32 opened=(uint32)(load>>32), queued=(uint32)load;
	if ( !opened || opened+2>productive ||
	     (uint64)queued*(productive-1)<(uint64)l->queued*(opened+1) ||
	     !xrtAtomic64CompareExchange(&peer->backlog,&load,0,XMEMORY_RELAXED,XMEMORY_RELAXED) )
		return false;
	/* Do not reuse this evidence while the close is pending. */
	XS_PClearReturns(&l->returns);
	p->wakeOnClose=peer;
	return true;
}

static void XS_PReturn(XS_PTx* t, bool reuse)
{
	XS_PLink* p=t->link;
	if ( !p ) return;
	XS_PLane* l=t->watch.lane;
	XS_PGroup* g=l->group;
	t->link=NULL;
	p->tx=NULL;
	if ( !p->closed ) {
		/* With no queue, an incompatible idle link must not own the last slot. */
		uint64 now=XS_IdleNow();
		if ( !g->maxWait && xrtAtomic32Load(&g->quota->open,XMEMORY_ACQUIRE)>=g->maxOpen ) reuse=false;
		/* A live stream belongs to one worker. Under contention bound its
		 * local burst, then give a different worker a chance to dial. */
		++p->served;
		if ( reuse && (!l->waitHead || p->served>=XS_PROXY_LOCAL_BURST || now>=p->turnEnd) &&
		     (XS_PYieldSlot(p,now) || (l->productive>=3 && XS_PShareSlot(p))) ) reuse=false;
		uint32 cached=xrtAtomic32Load(&l->cached,XMEMORY_RELAXED);
		if ( reuse && !p->eof && !XS_GenerationIsRetired(g->gen) && cached<g->maxIdle &&
		     !xrtNetBufSize(XS_PInput(p->wire)) && XS_PWatchStart(l,&p->watch,XS_PIdle) ) {
			if ( l->waitHead && l->opened>=3 )
				XS_PRecordReturn(&l->returns,&p->sample);
			p->expires=now+g->idleMs;
			p->prev=&l->idle;
			p->next=l->idle;
			if ( l->idle ) l->idle->prev=&p->next;
			l->idle=p;
			XS_PSetCached(l,cached,cached+1);
			XS_PWake(l);
			if ( p->paused && p->wire.tcp ) {
				p->paused=false;
				if ( !xrtNetStreamResume(p->wire.tcp) ) XS_PAbort(p->wire);
			}
		} else XS_PAbort(p->wire);
	}
	XS_PLinkRelease(p);
}

static bool XS_PConnectExpired(const XS_PTx* t, uint64 now)
{
	return now>=t->start && now-t->start>=t->watch.lane->group->connectMs;
}

/* Stream callbacks own one link reference, the transaction owns another.
 * Close can run inside send/abort. Do not touch the transaction after drive. */
static void XS_POpened(XS_PLink* p)
{
	XS_PTx* t=p->tx;
	if ( !t ) { XS_PAbort(p->wire); return; }
	uint64 now=XS_IdleNow();
	/* An Open arriving before the next sweep must still meet the deadline.
	 * Leave connected clear on timeout so an unsent GET can retry. */
	if ( XS_PConnectExpired(t,now) ) t->error=504;
	else {
		p->turnEnd=now+XS_PROXY_TICK_MS;
		/* The connect budget includes TLS. Upload can only start now. */
		t->lastUpload=now;
		p->connected=true;
	}
	XS_PDrive(t);
}

static void XS_PReadable(XS_PLink* p, bool eof)
{
	if ( eof ) p->eof=true;
	if ( p->tx ) XS_PDrive(p->tx);
	else {
		XS_PUncache(p);
		XS_PAbort(p->wire);
	}
}

static void XS_PClosed(XS_PLink* p, xnetresult rc)
{
	if ( !p->connected && p->tx && !p->tx->error &&
	     (rc==XNET_RESULT_TIMEOUT || XS_PConnectExpired(p->tx,XS_IdleNow())) ) p->tx->error=504;
	p->closed=true;
	XS_PUncache(p);
	--p->watch.lane->opened;
	if ( p->watch.lane->waitHead ) XS_PResetBacklog(p->watch.lane);
	if ( !p->group->maxWait ) xrtAtomic32Store(&p->group->quota->trimRequested,0,XMEMORY_RELEASE);
	XS_PRefundLink(p);
	if ( p->wakeOnClose && XS_GenerationRetain(p->group->gen) ) XS_PPostWake(p->wakeOnClose);
	if ( p->tx ) XS_PDrive(p->tx);
	XS_PLinkRelease(p);
}

static void XS_PTcpOpen(xnetstream* s, ptr d) { (void)s; XS_POpened(d); }
static void XS_PTcpRead(xnetstream* s,xnetbuf* b,ptr d)
{
	(void)s; (void)b;
	XS_PReadable(d,false);
}
static void XS_PTcpEnd(xnetstream* s,ptr d) { (void)s; XS_PReadable(d,true); }
static void XS_PTcpDrain(xnetstream* s,ptr d)
{
	(void)s;
	XS_PLink* p=d;
	if ( p->tx ) XS_PDrive(p->tx);
}
static void XS_PTcpLow(xnetstream* s,size_t n,ptr d) { (void)n; XS_PTcpDrain(s,d); }
static void XS_PTcpClose(xnetstream* s,xnetresult rc,const xerror* e,ptr d)
{
	(void)s; (void)e;
	XS_PClosed(d,rc);
}

static const xnetstreamevents g_PEvents={
	XS_PTcpOpen,XS_PTcpRead,XS_PTcpEnd,NULL,XS_PTcpLow,XS_PTcpDrain,XS_PTcpClose
};

static void XS_PTlsOpen(xtlsstream* s,ptr d) { (void)s; XS_POpened(d); }
static void XS_PTlsRead(xtlsstream* s,const xnetbuf* b,ptr d)
{
	(void)s; (void)b;
	XS_PReadable(d,false);
}
static void XS_PTlsEnd(xtlsstream* s,ptr d) { (void)s; XS_PReadable(d,true); }
static void XS_PTlsDrain(xtlsstream* s,ptr d) { (void)s; XS_PTcpDrain(NULL,d); }
static void XS_PTlsClose(xtlsstream* s,xnetresult rc,const xerror* e,ptr d)
{
	(void)s; (void)e;
	XS_PClosed(d,rc);
}

static const xtlsstreamevents g_PTlsEvents={
	XS_PTlsOpen,XS_PTlsRead,XS_PTlsEnd,XS_PTlsDrain,XS_PTlsDrain,XS_PTlsClose,NULL
};

static bool XS_PDial(XS_PLink* p, XS_PLane* l)
{
	XS_PGroup* g=l->group;
	xnetstreamconfig tcp;
	XS_PTransportConfig(&tcp,g);
	if ( g->verifier ) {
		xtlsclientconfig cfg;
		xrtTlsClientConfigInit(&cfg);
		cfg.Verifier=g->verifier;
		cfg.VerifyName=g->verifyName.Size ? g->verifyName : p->peer->host;
		xnetaddr literal;
		if ( !xrtNetAddrTryParse(&literal,cfg.VerifyName,0) ) cfg.ServerName=cfg.VerifyName;
		p->wire.tls=xrtTlsStreamConnect(g->gen->pServer->Engine,&p->address,l->index,
			&tcp,&cfg,NULL,&g_PTlsEvents,p);
		return p->wire.tls!=NULL;
	}
	p->wire.tcp=xrtNetStreamConnect(g->gen->pServer->Engine,&p->address,l->index,&tcp,&g_PEvents,p);
	return p->wire.tcp!=NULL;
}

/* Inspect only the executing worker's lists. The recipient may belong
 * to a different worker in the same generation. Never read its FIFO. */
static XS_PLink* XS_PBorrowIdle(XS_PLane* lane, uint32 worker)
{
	XS_PConfig* cfg=lane->group->config;
	if ( !xrtAtomic64Load(&g_XS_StreamShortage,XMEMORY_RELAXED) ) return NULL;
	for ( unsigned i=0;i<cfg->count;++i ) {
		XS_PLane* other=&cfg->groups[i].lanes[worker];
		XS_PLink* p=other->idle;
		if ( !p || other->waitHead || other==lane ) continue;
		if ( !XS_StreamCoverShortage(XS_PBufferCost(p->group)) ) return NULL;
		p->trimClaimed=true;
		p->wakeOnClose=lane;
		return p;
	}
	return NULL;
}

/* Abort may complete inside this call or on a subsequent worker turn.
 * Retry immediately only if the terminal callback already paid the credit. */
static bool XS_PEvict(XS_PLink* p)
{
	++p->refs;
	XS_PUncache(p);
	XS_PAbort(p->wire);
	bool closed=p->closed;
	XS_PLinkRelease(p);
	return closed;
}

static void XS_PReclaim(xnetworker* worker, ptr data)
{
	XS_PLane* lane=data;
	XS_PLink* p=XS_PBorrowIdle(lane,xrtNetWorkerIndex(worker));
	if ( p ) XS_PEvict(p);
	XS_GenerationRelease(lane->group->gen);
}

static int XS_PAcquire(XS_PTx* t, uint64 now)
{
	XS_PLane* l=t->watch.lane;
	XS_PGroup* g=l->group;
	if ( t->waiting ) {
		if ( t->waitFor==XS_P_WAIT_DNS ) {
			if ( now-t->start>=g->connectMs ) return 504;
		} else {
			if ( now-t->start>=g->waitMs ) return 503;
			if ( l->waitHead!=t ) return 0;
		}
		/* A peer can enter cooldown while this request waits for DNS or
		 * capacity. Revisit the choice before reusing or dialing a link. */
		if ( t->peer && g->count>1 && xrtAtomic64Load(&t->peer->failedUntil,XMEMORY_ACQUIRE)>now )
			t->peer=NULL;
	}
	if ( !t->peer ) {
		t->peer=XS_PNextPeer(g->peers,g->count,&t->next,now);
		if ( !t->peer ) return 503;
	}
	xnetaddr target;
	int dns=XS_PAddress(g,t->peer,now,&target);
	if ( dns<0 ) return 502;
	if ( !dns ) return XS_PWait(t,XS_P_WAIT_DNS,now);
	if ( l->waitHead && l->waitHead!=t ) return XS_PWait(t,XS_P_WAIT_SLOT,now);
	XS_PLink* p=l->idle;
	while ( p && (p->site!=t->client->iSite || p->peer!=t->peer || !xrtNetAddrEqual(&p->address,&target)) ) p=p->next;
	/* The periodic timer only reaps idle entries. Check the deadline again
	 * on checkout, including timeouts shorter than the next timer tick. */
	if ( p && now<p->expires ) { t->reused=true; XS_PUncache(p); }
	else {
		XS_PAdmission admission=XS_PReserveHttp(l,now);
		if ( admission!=XS_P_GRANTED ) {
			/* Prefer the expired match, then another idle link in this group. */
			XS_PLink* stale=p ? p : l->idle;
			if ( admission==XS_P_PROCESS_FULL ) {
				if ( stale ) stale->trimClaimed=XS_StreamCoverShortage(XS_PBufferCost(g));
				else stale=XS_PBorrowIdle(l,l->index);
			}
			if ( !stale && admission==XS_P_GROUP_FULL && !g->maxWait ) XS_PRequestIdle(l,false);
			if ( !stale || !XS_PEvict(stale) || XS_PReserveHttp(l,now)!=XS_P_GRANTED )
				return XS_PWait(t,XS_P_WAIT_SLOT,now);
		}
		p=xrtCalloc(1,sizeof(*p));
		if ( !p || !XS_GenerationRetain(g->gen) ) {
			xrtFree(p);
			XS_PRelease(g,false);
			return 503;
		}
		p->watch.lane=l;
		p->group=g;
		p->peer=t->peer;
		p->address=target;
		p->site=t->client->iSite;
		p->refs=1;
		if ( !XS_PDial(p,l) ) {
			XS_PRelease(g,false);
			XS_GenerationRelease(g->gen);
			xrtFree(p);
			return 502;
		}
		++l->opened;
		if ( l->waitHead ) XS_PResetBacklog(l);
	}
	/* A successful checkout advances the FIFO. Time spent behind this
	 * request is not evidence that the next head lacks local capacity. */
	l->lastGrant=now;
	XS_PLeaveWait(t);
	t->waitFor=XS_P_WAIT_NONE;
	if ( !t->acquired ) t->acquired=now;
	++p->refs;
	p->tx=t;
	t->link=p;
	t->start=t->lastUpload=t->lastRead=t->lastWrite=now;
	return 0;
}

/* A tunnel can keep receiving heartbeats while its opposite write queue
 * is stuck. Observe drains independently of bytes newly accepted in PStep. */
static bool XS_PWriteStalled(XS_PWire dest,size_t* previous,uint64* last,uint64 now,uint32 limit)
{
	size_t pending=XS_PPending(dest);
	if ( !pending || !*previous || pending<*previous ) *last=now;
	*previous=pending;
	return pending && now>=*last && now-*last>=limit;
}

/* Informational responses and partial headers are not the final head.
 * An early rejection during upload has no response deadline yet. */
static bool XS_PHeaderExpired(const XS_PTx* t, uint64 now)
{
	return t->sent && !t->received && now>=t->lastUpload &&
		now-t->lastUpload>=t->watch.lane->group->headerMs;
}

/* Called on a connected link. An early final response ends the upload
 * even if the client still has a request body to send. */
static bool XS_PTransferExpired(const XS_PTx* t, uint64 now)
{
	XS_PGroup* g=t->watch.lane->group;
	if ( !t->received )
		return !t->sent && now>=t->lastUpload && now-t->lastUpload>=g->writeMs;
	/* Backpressure suspends reading. The final drain has a write deadline. */
	return !t->responseDone && !t->link->paused &&
		now>=t->lastRead && now-t->lastRead>=g->readMs;
}

/* A paused transport may not deliver a reset until the next read or
 * write. Observe terminal flags only, without consuming input or SO_ERROR.
 * A hangup alone can be a client still waiting for its response after FIN. */
enum { XS_P_RESET_BATCH=32, XS_P_RESET_INTERVAL=8, XS_P_RESET_FOUND=UINT8_MAX };

#ifdef _WIN32
typedef WSAPOLLFD XS_PPollFd;
#else
typedef struct pollfd XS_PPollFd;
#endif

static int XS_PPollClients(XS_PPollFd* fds, unsigned count)
{
#ifdef _WIN32
	return WSAPoll(fds,count,0);
#else
	return poll(fds,count,0);
#endif
}

/* Look ahead only within this worker's current sweep. Mark results before
 * any close callback can remove another watch. The clock still visits each
 * surviving watch in order and owns the only cursor across callbacks. */
static void XS_PCheckResets(XS_PWatch* first)
{
	XS_PPollFd fds[XS_P_RESET_BATCH];
	XS_PTx* clients[XS_P_RESET_BATCH];
	unsigned count=0, left=XS_P_RESET_BATCH;
	for ( XS_PWatch* w=first; w && left; w=w->next,--left ) {
		if ( w->tick!=first->tick ) continue;
		XS_PTx* t=(XS_PTx*)w;
		if ( t->resetTicks!=1 ) continue;
		/* Each due transaction, including first, still counts this sweep. */
		t->resetTicks=XS_P_RESET_INTERVAL+1;
		xnetsocket socket=xrtNetStreamSocket(XS_HttpTransport(&t->client->tReg));
		if ( !socket ) continue;
		fds[count]=(XS_PPollFd){.fd=xrtNetSocketNative(socket)};
		clients[count++]=t;
	}
	if ( !count ) return;
	int ready=XS_PPollClients(fds,count);
	if ( !ready ) return;
	for ( unsigned i=0;i<count;++i ) {
		/* A failed batch must not mask resets on other valid sockets. */
		if ( ready<0 && (count==1 || XS_PPollClients(&fds[i],1)<=0) ) continue;
		if ( (fds[i].revents&(POLLERR|POLLHUP))==(POLLERR|POLLHUP) )
			clients[i]->resetTicks=XS_P_RESET_FOUND;
	}
}

static void XS_PTick(XS_PWatch* w, uint64 now)
{
	XS_PTx* t=(XS_PTx*)w;
	XS_PGroup* g=w->lane->group;
	/* Check on the first sweep after pausing, then once per eight sweeps.
	 * The normal close callback owns cancellation and refunds all credits. */
	if ( t->resetTicks && now!=UINT64_MAX ) {
		if ( t->resetTicks==1 ) XS_PCheckResets(w);
		if ( t->resetTicks==XS_P_RESET_FOUND ) {
			t->resetTicks=0;
			XS_PAbort(XS_PClient(t->client));
			return;
		}
		--t->resetTicks;
	}
	if ( now==UINT64_MAX ) {
		if ( !t->error ) t->error=503;
		/* No timer remains to bound a new or ongoing final drain. */
		if ( t->committed ) t->downstreamError=true;
	} else if ( !t->link && !t->draining ) {
		/* Only the head can acquire capacity. Expire other entries in O(1). */
		if ( t->waitPrev && w->lane->waitHead!=t && now-t->start<g->waitMs ) return;
		/* A lane with a link can still be stalled (e.g. a long tunnel).
		 * Allow up to half the queue budget, capped at four sweeps, since
		 * its last grant before asking peers to give up a live link. */
		uint32 grace=g->waitMs/2;
		if ( grace>4*XS_PROXY_TICK_MS ) grace=4*XS_PROXY_TICK_MS;
		if ( w->lane->waitHead==t ) XS_PSampleBacklog(w->lane,now);
		if ( w->lane->waitHead==t && now>=t->start+XS_PROXY_TICK_MS && now-t->start<g->waitMs ) {
			if ( now>=w->lane->lastGrant+grace ) XS_PJoinReady(w->lane);
			else XS_PRequestIdle(w->lane,true);
		}
	} else if ( t->link && !t->link->connected ) {
		if ( XS_PConnectExpired(t,now) ) t->error=504;
		else return;
	} else {
		if ( XS_PWriteStalled(XS_PClient(t->client),&t->queuedDown,&t->lastWrite,now,g->writeMs) ) {
			t->downstreamError=true;
			if ( !t->error ) t->error=504;
		} else if ( t->draining ) {
			if ( t->queuedDown ) return;
		} else if ( t->tunnel && XS_PWriteStalled(t->link->wire,&t->queuedUp,&t->lastUpload,now,g->writeMs) )
			t->error=504;
		else if ( XS_PHeaderExpired(t,now) || XS_PTransferExpired(t,now) ) t->error=504;
		else return;
	}
	XS_PDrive(t);
}

static int XS_PFlush(XS_PWire dest, XS_POutput* out)
{
	xstrview v=xrtStrBufView(&out->bytes);
	size_t size=XS_PSendSize(dest,v.Size-out->offset);
	if ( !size ) return 0;
	int n=XS_PSend(dest,v.Data+out->offset,size);
	if ( n>0 ) {
		out->offset+=(size_t)n;
		if ( out->offset==v.Size ) {
			out->offset=0;
			xrtStrBufClear(&out->bytes);
		}
	}
	return n;
}

static bool XS_PHas(XS_POutput* out)
{
	return xrtStrBufView(&out->bytes).Size!=0;
}

/* Send copies its input. Do not retain an upload window for the lifetime
 * of a slow response, SSE stream or WebSocket tunnel. Safe on cleanup too. */
static void XS_PReleaseUpload(XS_PTx* t)
{
	xrtStrBufFree(&t->request.bytes);
	XS_HttpReleaseBody(t->client);
}

static int XS_PReadHead(XS_PTx* t)
{
	XS_PLink* p=t->link;
	const xnetbuf* b=XS_PInput(p->wire);
	size_t n=xrtNetBufSize(b);
	if ( !n ) return p->eof ? -1 : 0;
	uint64 now=XS_IdleNow();
	if ( XS_PHeaderExpired(t,now) ) return 504;
	if ( !t->first ) t->first=now;
	unsigned char bytes[XS_PROXY_HEAD];
	if ( n>sizeof(bytes) ) n=sizeof(bytes);
	xhttp1head h;
	xhttpfield fields[96];
	xrtHttp1HeadInit(&h,fields,96);
	xhttp1status rc=XS_PParseHead(b,n,&t->headScan,bytes,&h);
	if ( rc==XHTTP1_MORE ) return n==sizeof(bytes) || p->eof || !XS_PReadMore(p->wire) ? -1 : 0;
	if ( rc==XHTTP1_READY ) t->status=h.Status;
	if ( rc==XHTTP1_READY && h.Status==101 ) {
		XS_HttpRecord* r=t->client;
		if ( !t->sent || !r->route->websocket || !(r->tHead.Flags&XHTTP1_UPGRADE) ||
		     !XS_PUpgrade(&r->tHead,&h) ||
		     !XS_PResponseHead(&t->response.bytes,&h,t->plan,false,r->route,p->peer) )
			return -1;
		t->received=t->tunnel=t->closeClient=t->closeBackend=true;
		return XS_PConsume(p->wire,h.Bytes) ? 1 : -1;
	}
	if ( rc!=XHTTP1_READY || (h.Flags&XHTTP1_TRANSFER_OTHER) ||
	     !xrtHttp1ResponseBodyPlan(&h,t->client->tHead.Method,&t->plan) ) return -1;
	if ( h.Status<200 ) {
		t->headScan=(XS_PHeadScan){0};
		return XS_PConsume(p->wire,h.Bytes) ? 1 : -1;
	}
	t->received=true;
	t->closeBackend=(h.Flags&XHTTP1_CONNECTION_CLOSE) || t->plan.Mode==XHTTP1_BODY_CLOSE ||
		h.Version==XHTTP_VERSION_1_0 || !t->sent;
	if ( !t->sent ) {
		t->closeClient=true;
		/* A final response ends the upload, even when the backend rejected it early. */
		xrtAtomic64Store(&t->client->tReadDeadline,0,XMEMORY_RELEASE);
	}
	if ( !XS_PResponseHead(&t->response.bytes,&h,t->plan,t->closeClient,t->client->route,p->peer) ||
	     !xrtHttp1BodyInit(&t->reader,&t->plan,NULL,0,NULL) ) return -1;
	t->responseDone=xrtHttp1BodyDone(&t->reader) || t->plan.Mode==XHTTP1_BODY_NONE;
	if ( !XS_PConsume(p->wire,h.Bytes) ) return -1;
	if ( !t->sent ) {
		/* Neither side can be reused after an early final response. Discard
		 * the unread prefix only after copying the borrowed response head. */
		if ( !XS_PConsume(XS_PClient(t->client),XS_HttpAvail(t->client)) ) {
			t->downstreamError=true;
			return -1;
		}
		XS_PReleaseUpload(t);
	}
	return 1;
}

/* Queued streaming uploads can watch for a reset within their body
 * window. Never consume or forward the prefix until the upstream is ready. */
static size_t XS_PUploadWindow(const XS_HttpRecord* r)
{
	/* Reserve only the window PBody can forward. A TLS record may already
	 * extend past it, leaving no room to request another complete record. */
	size_t window=r->pRuntime->iReceiveLimit;
	if ( window>XS_PROXY_WINDOW ) window=XS_PROXY_WINDOW;
	if ( r->tPlan.Mode==XHTTP1_BODY_FIXED && r->tPlan.Length<window )
		window=(size_t)r->tPlan.Length;
	return window;
}

/* EOF while waiting for an upstream can make a streaming upload impossible.
 * Probe a private reader once. A complete request still needs the original
 * reader and all its bytes when the link becomes writable. */
static int XS_PUploadEnd(XS_HttpRecord* r)
{
	const xnetbuf* buf=XS_HttpBuffer(r);
	size_t avail=buf ? xrtNetBufSize(buf) : 0;
	if ( r->tPlan.Mode==XHTTP1_BODY_FIXED ) return avail<r->tPlan.Length ? 400 : 0;
	xhttp1body probe;
	xhttpfield trailers[XS_HTTP_MAX_TRAILERS];
	if ( !xrtHttp1BodyInit(&probe,&r->tPlan,trailers,XS_HTTP_MAX_TRAILERS,&r->tBody.Limits) ) return 500;
	int ready=XS_HttpProbeChunked(buf,&probe,avail,SIZE_MAX,NULL);
	if ( !ready ) return 400;
	return ready==1 ? 0 : ready;
}

/* For a validated body the allowance is its exact wire length. Stop
 * extending the buffer once extra bytes arrive, including pipelined data.
 * End-of-input alone is a half-close and does not cancel the transaction. */
static bool XS_PWatchClient(XS_PTx* t, size_t watchBytes)
{
	XS_HttpRecord* r=t->client;
	if ( r->bEnd ) return true;
	size_t n=XS_HttpAvail(r);
	/* At the exact TCP buffer limit xrt cannot post another read either. */
	if ( n>watchBytes || (r->tReg.pTcp && n>=r->pRuntime->iReceiveLimit) ) {
		if ( !t->resetTicks ) t->resetTicks=1;
		XS_HttpPause(r);
		return true;
	}
	t->resetTicks=0;
	if ( watchBytes && r->tReg.pTls ) return XS_PReadMore(XS_PClient(r));
	if ( r->bPaused ) {
		r->bPaused=false;
		return xrtNetStreamResume(r->tReg.pTcp);
	}
	return true;
}

/* Each turn pumps both directions. Even during an upload an upstream can
 * send an early response. Any terminal callback only sets a flag on reentry. */
static int XS_PStep(XS_PTx* t)
{
	XS_HttpRecord* r=t->client;
	XS_PLink* p=t->link;
	XS_PWire down=XS_PClient(r);
	if ( p && p->closed ) return 502;
	if ( !p || !p->connected ) return XS_PWatchClient(t,t->watchBytes) ? 0 : 400;
	int rc;
	if ( XS_PUploading(t) ) {
		t->resetTicks=0;
		if ( XS_PHas(&t->request) ) {
			rc=XS_PFlush(p->wire,&t->request);
			if ( rc>0 ) { t->wrote=true; t->uploaded+=(uint64)rc; }
			if ( rc<0 ) return 502;
			if ( rc>0 ) { t->lastUpload=XS_IdleNow(); return 1; }
			XS_HttpPause(r);
		} else if ( !t->requestDone ) {
			/* Start the service deadline only when the reader actually needs more
			 * input. Upload progress renews write_idle_timeout, never body_timeout. */
			uint64 ms=r->route->stream ? r->pRuntime->iBodyMs : 0;
			uint64 deadline=ms ? xrtAtomic64Load(&r->tReadDeadline,XMEMORY_RELAXED) : 0;
			if ( deadline && XS_IdleNow()>=deadline ) {
				t->downstreamError=true;
				return 408;
			}
			rc=XS_PBody(down,&r->tBody,r->pRuntime->iReceiveLimit,&t->request,r->bEnd,&t->requestDone);
			if ( rc<0 ) return rc==-2 ? 413 : 400;
			if ( deadline && t->requestDone )
				xrtAtomic64Store(&r->tReadDeadline,0,XMEMORY_RELEASE);
			else if ( !rc && ms && !deadline )
				xrtAtomic64Store(&r->tReadDeadline,XS_IdleNow()+ms,XMEMORY_RELEASE);
			if ( rc>0 ) { t->lastUpload=XS_IdleNow(); return 1; }
			if ( r->bPaused ) {
				r->bPaused=false;
				if ( !xrtNetStreamResume(down.tcp) ) return 400;
			}
		} else {
			t->sent=true;
			t->lastUpload=XS_IdleNow();
			XS_PReleaseUpload(t);
		}
	}
	if ( !XS_PUploading(t) && !t->tunnel ) {
		/* Late upload bytes can hide a reset behind a paused reader. After
		 * an early final response neither side can be reused. Discard at most
		 * one upload window in total, without renewing either deadline. */
		if ( !t->sent && r->route->stream && t->watchBytes ) {
			size_t n=XS_HttpAvail(r);
			if ( n>t->watchBytes ) n=t->watchBytes;
			if ( n ) {
				t->watchBytes-=n;
				return XS_PConsume(down,n) ? 1 : 400;
			}
		}
		if ( !XS_PWatchClient(t,0) ) return 400;
	}
	if ( XS_PHas(&t->response) ) {
		rc=XS_PFlush(down,&t->response);
		if ( rc<0 ) { t->downstreamError=true; return 502; }
		if ( rc>0 ) {
			t->downloaded+=(uint64)rc;
			t->committed=true;
			t->lastWrite=XS_IdleNow();
			XS_RegistryTouch(&r->tReg);
			return 1;
		}
		if ( !p->paused ) {
			p->paused=true;
			if ( p->wire.tcp ) xrtNetStreamPause(p->wire.tcp);
		}
		return 0;
	}
	if ( t->tunnel ) {
		int up=XS_PPipe(down,p->wire,&r->bPaused);
		if ( up<0 || r->bClosed || p->closed ) return 502;
		int back=XS_PPipe(p->wire,down,&p->paused);
		if ( back<0 ) return 502;
		if ( up || back ) {
			t->uploaded+=(uint64)up;
			t->downloaded+=(uint64)back;
			XS_RegistryTouch(&r->tReg);
			t->lastRead=XS_IdleNow();
			if ( up ) t->lastUpload=t->lastRead;
			if ( back ) t->lastWrite=t->lastRead;
			return 1;
		}
		if ( (r->bEnd || p->eof) && !p->paused && !r->bPaused &&
		     !XS_PPending(p->wire) && !XS_PPending(down) ) return 2;
		return 0;
	}
	if ( t->responseDone ) return 2;
	if ( p->paused ) {
		p->paused=false;
		t->lastRead=XS_IdleNow();
		if ( p->wire.tcp && !xrtNetStreamResume(p->wire.tcp) ) return 502;
	}
	if ( !t->received ) rc=XS_PReadHead(t);
	else rc=XS_PBody(p->wire,&t->reader,XS_PROXY_WINDOW,&t->response,p->eof,&t->responseDone);
	if ( rc<0 ) return 502;
	if ( rc==1 ) t->lastRead=XS_IdleNow();
	return rc;
}

/* Never replay bytes. A connection failure can switch to one other
 * address only before the first write, for a bodyless GET or HEAD. */
static bool XS_PRetry(XS_PTx* t)
{
	XS_PGroup* g=t->watch.lane->group;
	XS_HttpRecord* r=t->client;
	if ( t->downstreamError || t->tunnel || !t->peer || g->count<2 || (t->error!=502 && t->error!=504) ||
	     (t->error==504 && t->link && t->link->connected && (XS_PUploading(t) || t->link->paused)) )
		return false;
	xrtAtomic64Store(&t->peer->failedUntil,XS_IdleNow()+g->cooldown,XMEMORY_RELEASE);
	if ( !g->retry || t->attempts || t->wrote || t->committed || t->received ||
	     r->tPlan.Mode!=XHTTP1_BODY_NONE || (r->tHead.Flags&XHTTP1_UPGRADE) ||
	     (r->tHead.MethodCode!=XHTTP_METHOD_GET && r->tHead.MethodCode!=XHTTP_METHOD_HEAD) ) return false;
	++t->attempts;
	XS_PReturn(t,false);
	t->error=0;
	t->peer=NULL;
	t->headScan=(XS_PHeadScan){0};
	t->start=XS_IdleNow();
	return true;
}

static void XS_PFinish(XS_PTx* t)
{
	XS_HttpRecord* r=t->client;
	XS_PGroup* g=t->watch.lane->group;
	bool abortClient=t->downstreamError;
	bool close=t->closeClient || t->error || r->bEnd || XS_GenerationIsRetired(g->gen);
	r->proxy=NULL;
	if ( !t->requestDone && r->pRuntime->iBodyMs ) xrtAtomic64Store(&r->tReadDeadline,0,XMEMORY_RELEASE);
	XS_PUnwatch(&t->watch);
	XS_PLeaveWait(t);
	XS_PReport(t);
	XS_PReturn(t,!r->bClosed && !t->error && !t->closeBackend && t->responseDone);
	if ( !t->sent ) XS_PReleaseUpload(t);
	if ( !r->bClosed && !abortClient && t->error && !t->committed ) {
		char response[160];
		int n=snprintf(response,sizeof(response),
			"HTTP/1.1 %d Proxy Error\r\nContent-Length: 0\r\nConnection: close\r\n\r\n",t->error);
		(void)XS_HttpSend(&r->tReg,response,(size_t)n);
	}
	xrtFree(t->reader.Trailers);
	xrtStrBufFree(&t->response.bytes);
	xrtFree(t);
	if ( r->bClosed ) return;
	/* A graceful close would wait for the same stalled output forever. */
	if ( abortClient ) {
		r->iPhase=XS_HTTP_CLOSING;
		XS_PAbort(XS_PClient(r));
		return;
	}
	if ( !close ) xrtAtomic32Store(&r->tReg.tProxyIdle,1,XMEMORY_RELEASE);
	XS_HttpFinishRequestNow(r,close);
	if ( !close && !r->bClosed ) {
		if ( XS_HttpAvail(r) && !XS_HttpYield(r) ) XS_HttpDrive(r);
		XS_HttpResume(r);
	}
}

/* A downstream write callback already pins both the record and its stream.
 * Other callers may need to finish a transaction after the stream has closed. */
static void XS_PDriveClient(XS_PTx* t, bool clientHeld)
{
	if ( t->driving ) { t->again=true; return; }
	XS_HttpRecord* r=t->client;
	if ( !clientHeld && !XS_HttpRecordRetain(r) ) return;
	XS_PWire down=XS_PClient(r);
	bool held=clientHeld || XS_PRef(down);
	t->driving=true;
	/* Either end can wake a tunnel. Check once per wake before new
	 * input can refresh the idle clock, not between buffered fragments. */
	if ( !t->error && !r->bClosed && t->link && t->link->connected && !t->link->closed &&
	     (!t->sent || t->received) && XS_PTransferExpired(t,XS_IdleNow()) ) t->error=504;
	int rc=0;
	do {
		t->again=false;
		if ( !held || r->bClosed ) break;
		if ( t->draining ) {
			rc=t->downstreamError || !XS_PPending(down) ? 2 : 0;
			break;
		}
		if ( r->bEnd && t->watchBytes && !t->wrote && !t->received && !t->error && r->route->stream ) {
			t->watchBytes=0;
			t->error=XS_PUploadEnd(r);
		}
		if ( !t->link && !t->error ) t->error=XS_PAcquire(t,XS_IdleNow());
		rc=t->error ? 0 : XS_PStep(t);
		if ( rc>2 ) t->error=rc;
		if ( t->error ) {
			if ( r->bClosed ) break;
			rc=XS_PRetry(t) ? 1 : 2;
		}
		/* Even a truncated response can have a blocked final write. Release
		 * the backend now, keep its failure for the log and never retry on Drain. */
		if ( rc==2 && t->committed && !r->bClosed && !t->downstreamError && XS_PPending(down) ) {
			t->draining=t->error ? XS_P_DRAIN_FAILURE : XS_P_DRAIN_RESPONSE;
			XS_PReturn(t,!t->error && !t->closeBackend && t->responseDone);
			rc=0;
		}
	} while ( rc!=2 && (rc==1 || t->again) );
	if ( r->bClosed || !held || rc==2 ) XS_PFinish(t);
	else t->driving=false;
	if ( clientHeld ) return;
	if ( held ) XS_PDrop(down);
	XS_HttpRecordRelease(r);
}

static void XS_PDrive(XS_PTx* t)
{
	XS_PDriveClient(t,false);
}

static int XS_PStart(XS_HttpRecord* r, size_t bufferedBody)
{
	XS_PTx* t=xrtCalloc(1,sizeof(*t));
	if ( !t ) return 503;
	t->client=r;
	XS_PGroup* g=r->route->group;
	/* A single peer never enters cooldown and needs no shared ticket. */
	if ( g->count==1 ) t->peer=g->peers;
	else t->next=xrtAtomic32FetchAdd(&g->cursor,1,XMEMORY_RELAXED);
	t->created=t->start=XS_IdleNow();
	t->requestDone=r->tPlan.Mode==XHTTP1_BODY_NONE || xrtHttp1BodyDone(&r->tBody);
	t->watchBytes=r->route->stream && !t->requestDone ? XS_PUploadWindow(r) : bufferedBody;
	t->closeClient=(r->tHead.Flags&XHTTP1_CONNECTION_CLOSE)!=0;
	xrtStrBufInit(&t->request.bytes);
	xrtStrBufInit(&t->response.bytes);
	unsigned i=xrtNetWorkerIndex(xrtNetStreamWorker(XS_HttpTransport(&r->tReg)));
	bool valid=XS_PRequestHead(r,&t->request.bytes);
	if ( !valid || !XS_PWatchStart(&g->lanes[i],&t->watch,XS_PTick) ) {
		xrtStrBufFree(&t->request.bytes);
		xrtStrBufFree(&t->response.bytes);
		xrtFree(t);
		return valid ? 503 : 400;
	}
	++t->watch.lane->active;
	r->iPhase=XS_HTTP_PROXY;
	r->proxy=t;
	XS_PDrive(t);
	return 0;
}

static int XS_PSelect(XS_HttpRecord* r, bool* expect)
{
	*expect=false;
	r->route=NULL;
	XS_PConfig* c=&r->pRuntime->proxy;
	if ( !c->sites ) return 0;
	XS_PSite* s=&c->sites[r->iSite];
	if ( !s->count ) return s->exclusive ? 404 : 0;
	if ( r->tHead.MethodCode==XHTTP_METHOD_CONNECT || r->tHead.Target.Data[0]!='/' ||
	     !XS_PPath(r->tPath,false) ) return 400;
	r->route=XS_PMatch(s,r->tPath);
	if ( !r->route ) return s->exclusive ? 404 : 0;
	if ( r->tHead.Version!=XHTTP_VERSION_1_1 || (r->tHead.Flags&XHTTP1_TRANSFER_OTHER) ) return 400;
	/* A bare Upgrade must still be rejected. Only use XHTTP1_UPGRADE after validation. */
	bool upgrade=false;
	for ( size_t i=0;i<r->tHead.FieldCount;++i ) {
		const xhttpfield* f=&r->tHead.Fields[i];
		if ( XS_PEqual(f->Name,"Upgrade") ) upgrade=true;
		else if ( XS_PEqual(f->Name,"Expect") ) {
			if ( *expect || !XS_PEqual(f->Value,"100-continue") ) return 417;
			*expect=true;
		}
	}
	if ( upgrade ) {
		xwsupgradeserverconfig options;
		xrtWsUpgradeServerConfigInit(&options);
		xwsupgrade handshake;
		if ( !r->route->websocket || !xrtWsUpgradeRequestCheck(&r->tHead,&options,&handshake) ||
		     (r->tHead.Flags&XHTTP1_CONNECTION_CLOSE) ) return 400;
	}
	return 0;
}
#endif
