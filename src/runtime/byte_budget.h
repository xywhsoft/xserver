#ifndef XS_RUNTIME_BYTE_BUDGET_H
#define XS_RUNTIME_BYTE_BUDGET_H

/* A reservation survives until its owning allocation is released. */
typedef struct XS_ByteBudget {
	xatomic64 Used;
	uint64 Limit;
} XS_ByteBudget;

static inline void XS_ByteBudgetInit(XS_ByteBudget* pBudget, uint64 iLimit)
{
	xrtAtomic64Init(&pBudget->Used, 0);
	pBudget->Limit = iLimit;
}

/* A growing buffer needs iMinimum bytes and can use spare capacity up to
 * iPreferred. Commit the actual grant in one CAS, even under contention. */
static inline uint64 XS_ByteBudgetReserveRange(XS_ByteBudget* pBudget, uint64 iMinimum, uint64 iPreferred)
{
	if ( iPreferred < iMinimum ) return 0;
	uint64 iUsed = xrtAtomic64Load(&pBudget->Used, XMEMORY_ACQUIRE);
	for ( ;; ) {
		if ( iUsed > pBudget->Limit || iMinimum > pBudget->Limit - iUsed ) return 0;
		uint64 iBytes = pBudget->Limit - iUsed;
		if ( iBytes > iPreferred ) iBytes = iPreferred;
		if ( xrtAtomic64CompareExchange(&pBudget->Used, &iUsed, iUsed + iBytes,
			XMEMORY_ACQ_REL, XMEMORY_ACQUIRE) ) return iBytes;
	}
}

static inline bool XS_ByteBudgetReserve(XS_ByteBudget* pBudget, uint64 iBytes)
{
	return XS_ByteBudgetReserveRange(pBudget, iBytes, iBytes) == iBytes;
}

static inline bool XS_ByteBudgetRelease(XS_ByteBudget* pBudget, uint64 iBytes)
{
	uint64 iUsed = xrtAtomic64Load(&pBudget->Used, XMEMORY_ACQUIRE);
	for ( ;; ) {
		if ( iBytes > iUsed ) return false;
		if ( xrtAtomic64CompareExchange(&pBudget->Used, &iUsed, iUsed - iBytes,
			XMEMORY_ACQ_REL, XMEMORY_ACQUIRE) ) return true;
	}
}

#endif
