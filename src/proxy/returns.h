#ifndef XS_PROXY_RETURNS_H
#define XS_PROXY_RETURNS_H

/* Each worker counts distinct links, not responses. Keep the three most
 * recent sweeps so staggered completions can contribute to one decision.
 * Only the lane owner reads or writes this history. */
#define XS_P_RETURN_SAMPLES 3u
typedef struct {
	uint64 current;
	unsigned count[XS_P_RETURN_SAMPLES];
} XS_PReturns;

/* Advance past every outstanding stamp, including zero on a new link. */
static void XS_PClearReturns(XS_PReturns* h)
{
	h->current+=XS_P_RETURN_SAMPLES;
	memset(h->count,0,sizeof(h->count));
}

/* A link belongs only to the bucket of its latest return. */
static void XS_PRecordReturn(XS_PReturns* h, uint64* stamp)
{
	if ( *stamp==h->current ) return;
	if ( h->current-*stamp<XS_P_RETURN_SAMPLES )
		--h->count[*stamp%XS_P_RETURN_SAMPLES];
	*stamp=h->current;
	++h->count[*stamp%XS_P_RETURN_SAMPLES];
}

static unsigned XS_PSampleReturns(XS_PReturns* h)
{
	unsigned links=0;
	for ( unsigned i=0;i<XS_P_RETURN_SAMPLES;++i ) links+=h->count[i];
	++h->current;
	h->count[h->current%XS_P_RETURN_SAMPLES]=0;
	return links;
}

#endif
