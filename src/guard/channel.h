#ifndef XS_GUARD_CHANNEL_H
#define XS_GUARD_CHANNEL_H

/* One anonymous-lifetime mailbox per launch. Only the random rendezvous name
 * crosses exec; no port, user command, process pointer or external PID file. */
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#endif

#define XS_GUARD_ENV "_XS_CHILD_CHANNEL_V1"
#define XS_GUARD_SCRIPTS 1024
#define XS_GREAD(n) __atomic_load_n(&(n), __ATOMIC_ACQUIRE)
#define XS_GWRITE(n,v) __atomic_store_n(&(n), (v), __ATOMIC_RELEASE)
_Static_assert(__atomic_always_lock_free(8,0), "guard requires lock-free 64-bit counters");

typedef struct {
	uint64 posted, ack, rejected, pending, tid, script, entered, progressAt, generation;
	char callback[80];
} XS_GWorker;

typedef struct {
	uint64 generation, progress;
	xnetaddr address;
	uint32 enabled, listener;
} XS_GEndpoint;

typedef struct {
	uint64 id, cookie, request, init, data, text, binary, dgram;
	char service[80], host[80], source[240], hash[65];
} XS_GScript;

typedef struct {
	uint64 parent, pid, mainTick, retired, streams, bodies, wsBytes;
	uint64 dumpHandle, dumpFile, dumpPid;
	uint32 dumpType;
	uint32 armed, ready, stop, stopping, workers, topology, failed;
	unsigned char policy[32];
	XS_GWorker worker[XS_GUARD_WORKERS];
	XS_GEndpoint endpoint[XS_GUARD_TARGETS];
	XS_GScript scripts[XS_GUARD_SCRIPTS];
} XS_GShared;

typedef struct {
	XS_GShared* data;
	char name[64];
#ifdef _WIN32
	HANDLE mapping, job;
#endif
} XS_GChannel;

static XS_GChannel g_GuardChild;
static XS_GShared* g_GuardBus; /* Set only in the business child, before the engine starts. */

static uint64 XS_GPid(void)
{
#ifdef _WIN32
	return GetCurrentProcessId();
#else
	return (uint64)getpid();
#endif
}

static uint64 XS_GThread(void)
{
#ifdef __linux__
	return (uint64)syscall(SYS_gettid);
#else
	return xrtThreadCurrentId();
#endif
}

static void XS_GChannelClose(XS_GChannel* c)
{
#ifdef _WIN32
	if ( c->data ) UnmapViewOfFile(c->data);
	if ( c->mapping ) CloseHandle(c->mapping);
	if ( c->job ) CloseHandle(c->job);
#else
	if ( c->data ) munmap(c->data,sizeof(*c->data));
	if ( c->name[0] ) shm_unlink(c->name);
#endif
	memset(c,0,sizeof(*c));
}

static bool XS_GChannelOpen(XS_GChannel* c, const char* token)
{
	bool create = !token;
	char generated[33];
	if ( create ) {
		unsigned char rnd[16];
		if ( !xrtSecureRandom(rnd,sizeof(rnd)) ) return false;
		for ( size_t i=0; i<sizeof(rnd); ++i ) snprintf(generated+2*i,3,"%02x",rnd[i]);
		token = generated;
	}
	if ( strlen(token)!=32 || strspn(token,"0123456789abcdef")!=32 ) return false;
#ifdef _WIN32
	snprintf(c->name,sizeof(c->name),"Local\\xs-%s",token);
	if ( create ) {
		c->mapping = CreateFileMappingA(INVALID_HANDLE_VALUE,NULL,PAGE_READWRITE,0,sizeof(XS_GShared),c->name);
		if ( !c->mapping || GetLastError()==ERROR_ALREADY_EXISTS ) goto fail;
		c->job = CreateJobObjectW(NULL,NULL);
		JOBOBJECT_EXTENDED_LIMIT_INFORMATION info = {0};
		info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
		if ( !c->job || !SetInformationJobObject(c->job,JobObjectExtendedLimitInformation,&info,sizeof(info)) )
			goto fail;
	} else c->mapping = OpenFileMappingA(FILE_MAP_ALL_ACCESS,FALSE,c->name);
	if ( !c->mapping ) goto fail;
	c->data = MapViewOfFile(c->mapping,FILE_MAP_ALL_ACCESS,0,0,sizeof(XS_GShared));
	if ( !c->data ) goto fail;
#else
	snprintf(c->name,sizeof(c->name),"/xs-%s",token);
	int fd = shm_open(c->name,O_RDWR | (create ? O_CREAT|O_EXCL : 0),0600);
	if ( fd<0 ) { c->name[0]=0; return false; }
	struct stat st;
	bool ok = create ? ftruncate(fd,sizeof(XS_GShared))==0 :
		(fstat(fd,&st)==0 && st.st_uid==geteuid() && st.st_size==(off_t)sizeof(XS_GShared));
	void* map = ok ? mmap(NULL,sizeof(XS_GShared),PROT_READ|PROT_WRITE,MAP_SHARED,fd,0) : MAP_FAILED;
	close(fd);
	if ( !create && map==MAP_FAILED ) c->name[0]=0;
	if ( map==MAP_FAILED ) goto fail;
	c->data = map;
#endif
	if ( create ) {
		memset(c->data,0,sizeof(*c->data));
		c->data->parent = XS_GPid();
	}
	return true;
fail:
	XS_GChannelClose(c);
	return false;
}

static bool XS_GAttach(void)
{
	const char* name = getenv(XS_GUARD_ENV);
	if ( !name ) return true;
	if ( !XS_GChannelOpen(&g_GuardChild,name) ) return false;
	XS_GShared* b = g_GuardChild.data;
#ifdef _WIN32
	_putenv_s(XS_GUARD_ENV,"");
#else
	unsetenv(XS_GUARD_ENV);
	if ( prctl(PR_SET_PDEATHSIG,SIGKILL)!=0 || (uint64)getppid()!=b->parent ) return false;
#endif
	/* Parent attaches the job and publishes this exact child's PID before
	 * allowing any script to run. A lost parent before that point is fatal. */
	for ( unsigned i=0; i<500 && !XS_GREAD(b->armed); i++ ) xrtSleep(10);
	if ( !XS_GREAD(b->armed) || b->pid!=XS_GPid() ) return false;
#ifndef _WIN32
	if ( shm_unlink(g_GuardChild.name)!=0 ) return false;
	g_GuardChild.name[0]=0;
#endif
	g_GuardBus=b;
	return true;
}

static bool XS_GPolicyHash(XS_App* app, unsigned char out[32])
{
	size_t n=0;
	str json = app->Guard ? xrtJsonStringify(app->Guard,false,&n) : NULL;
	bool ok = json && xrtSha256(json,n,out);
	xrtFree(json);
	return ok;
}

#endif
