/**
 * Xbox Memory Layout Implementation
 *
 * Maps the XBE data sections to their expected virtual addresses on Windows.
 * This is critical for the recompiled code which references globals by
 * absolute address (e.g., mov eax, [0x004D532C]).
 *
 * Implementation:
 * 1. VirtualAlloc a contiguous region at XBOX_BASE_ADDRESS
 * 2. Copy .rdata and initialized .data from the XBE
 * 3. Zero-fill the BSS region
 * 4. Set memory protection (read-only for .rdata)
 */

#include "xbox_memory_layout.h"
#include <stdlib.h>
#include <unistd.h>
#include "kernel.h"
#include <stdio.h>
#include <time.h>
#include <string.h>
#include <setjmp.h>
#include <signal.h>

/* XBE header field offsets (per xboxdevwiki.net/Xbe) */
#define XBE_MAGIC_OFFSET        0x0000
#define XBE_BASE_ADDR_OFFSET    0x0104
#define XBE_HEADER_SIZE_OFFSET  0x0108
#define XBE_SECTION_COUNT_OFFSET 0x011C
#define XBE_SECTION_HEADERS_OFFSET 0x0120
#define XBE_TLS_ADDR_OFFSET     0x012C

/* XBE section header layout (56 bytes each) */
#define SECTHDR_FLAGS       0x00
#define SECTHDR_VA          0x04
#define SECTHDR_VSIZE       0x08
#define SECTHDR_RAW_OFFSET  0x0C
#define SECTHDR_RAW_SIZE    0x10
#define SECTHDR_NAME_ADDR   0x14
#define SECTHDR_SIZE        56

static void *g_memory_base = NULL;
static size_t g_memory_size = 0;
static ptrdiff_t g_memory_offset = 0;  /* actual_base - XBOX_BASE_ADDRESS */

/* Actual mapped RAM for this run; see the header. Default retail 64 MB. */
size_t g_xbox_total_ram = XBOX_TOTAL_RAM;
size_t g_xbox_map_size = 0;   /* 0 = same as RAM */

void xbox_SetTotalRam(size_t bytes)
{
    g_xbox_total_ram = bytes;
}


void xbox_SetMapSize(size_t bytes)
{
    g_xbox_map_size = bytes;
}

/* File mapping handle for the Xbox memory region.
 * Using CreateFileMapping + MapViewOfFileEx allows mirror views to alias
 * the same physical pages as the base region, so writes to mirror addresses
 * (which wrap modulo 64 MB on real Xbox hardware) correctly modify the
 * underlying data. */
static HANDLE g_mapping_handle = NULL;

/* Mirror view pointers for cleanup */
static void *g_mirror_views[XBOX_NUM_MIRRORS] = {0};
static void *g_tiled_view = NULL;

/* Contiguous / physical memory window (see MemoryLayoutInit).
 * XBOX_CONTIG_BASE / XBOX_CONTIG_SIZE come from kernel.h - the bridges need
 * the same numbers for MmClaimGpuInstanceMemory. */
static void *g_contig_memory = NULL;

/* NV2A GPU register aperture (see MemoryLayoutInit). Backed as plain RAM so
 * that D3D8 code linked into the title can poke it without faulting. */
#define XBOX_NV2A_BASE 0xFD000000u
#define XBOX_NV2A_SIZE (16u * 1024u * 1024u)
static void *g_nv2a_memory = NULL;

/* MCPX southbridge register span: APU 0xFE800000 through NIC 0xFEF00000. */
#define XBOX_MCPX_BASE 0xFE800000u
#define XBOX_MCPX_SIZE (8u * 1024u * 1024u)
static void *g_mcpx_memory = NULL;

/* Flash ROM. The console's 256 KB flash is mirrored through the top of the
 * address space, and the MCPX span above stops one page short of it -- so a
 * title that touches it faulted on an address that is perfectly ordinary on
 * hardware.
 *
 * The Xbox Dashboard does, from two directions at once: its XIP workers hash
 * 64 KB from 0xFF000000 (it verifies archives against digests), and its render
 * path writes to 0xFF000040. Both are hard faults today, and they kill the
 * process a few dozen lines after its first frame clears.
 *
 * Plain memory, like the other two apertures, and mapped for the same stated
 * reason: a read of zero is survivable, a fault is not. Zeros are not the
 * console's BIOS, so a digest taken over this will not match one taken over
 * real flash -- that is a separate question from whether the access should
 * fault, and this is the half that has an obviously right answer. */
#define XBOX_FLASH_BASE 0xFF000000u
#define XBOX_FLASH_SIZE (1u * 1024u * 1024u)
static void *g_flash_memory = NULL;
/* How much of the tiled aperture can exist.
 *
 * Two ceilings, both below the mapped RAM size once that is large:
 *
 *   - it starts at 0xF0000000 in a 32-bit guest address space, so it can
 *     never reach past 0x100000000; and
 *   - the NV2A register aperture sits at 0xFD000000, which is where the
 *     window really ends on hardware.
 *
 * Asking for the full RAM size overlapped both and MapViewOfFileEx failed
 * with ERROR_INVALID_ADDRESS -- a warning at startup and then a fault on the
 * title's first surface write, with nothing connecting the two. */
/* How much guest address space is mapped.
 *
 * For anything that dereferences an address it read out of guest memory --
 * a descriptor pointer a device model follows, say. Those are attacker-ish
 * input in the only sense that matters here: the title can leave one
 * uninitialised, and 0xCCCCCCCC dereferenced is a crash in the runtime
 * rather than a fault the title would have taken. */
size_t xbox_GetMappedSize(void)
{
    return g_memory_size;
}

static size_t xbox_TiledApertureSize(void)
{
    uint64_t end = XBOX_NV2A_BASE < 0x100000000ULL
                 ? XBOX_NV2A_BASE : 0x100000000ULL;
    size_t max = (size_t)(end - XBOX_TILED_BASE);
    return g_memory_size < max ? g_memory_size : max;
}

static HANDLE g_nv2a_ack_thread = NULL;
static volatile LONG g_nv2a_ack_stop = 0;

/*
 * Waking the "GPU" when the title kicks it.
 *
 * The ack thread below is the GPU: it clears D3D's handshake bits and runs
 * the pushbuffer. It used to find work by polling every 200 us, and on this
 * host a 200 us nanosleep is 200-1000 us. D3D's KickOff sets the write-
 * combine flush bit (0x100410, 0x10000) and spins until it clears, so every
 * kickoff cost the game thread up to a whole sleep: sampled in the DJ K
 * scene, the game thread spent 84% of its time in that spin (sub_001912A0)
 * while the ack thread slept 65% of its time -- two threads waiting on each
 * other. The scene ran at 42-56 fps instead of 60, and it is timed in
 * frames, so DJ K's mouth fell behind his voice.
 *
 * The title's side, a wrapper on KickOff in the port's manual overrides,
 * calls xbox_nv2a_hurry(1) on the way in and (0) on the way out: while it is
 * set the ack thread polls without sleeping, so the flush bit is cleared the
 * moment it is set. On the way out it calls xbox_nv2a_kick() for the new
 * DMA_PUT. Otherwise the ack thread waits on a condition variable with the
 * old period as its timeout, so a kick is served in microseconds and nothing
 * else changes. RECOMP_NV2A_KICK=0 turns both off (polling only, as before).
 */
#if !defined(_WIN32) || defined(XBOXRECOMP_WIN_GL)
#include <pthread.h>
#include <sched.h>
static int s_kick_on = -1;
static volatile int s_hurry;
#if defined(_WIN32)
/* On Windows the wait is Windows' own: an auto-reset event for the kick and a
 * high-resolution waitable timer (Windows 10 1803 on; a plain one before) for
 * the timeout.
 *
 * pthread_cond_timedwait there is winpthreads': it waits whole milliseconds,
 * then waits again until GetTickCount64, which moves in 15.6 ms steps, says
 * the time is up. Measured on Windows 11, a 200 us wait that timed out took
 * 12 ms on average and up to 17.5. This thread is also what ends the title's
 * vblank handler's spin (vblank_intr_tick), and the handler holds the guest
 * lock while it spins: the lock was held up to a third of the time, where
 * Linux holds it for 2-5%, with the game thread queued behind it. */
static HANDLE s_kick_ev, s_kick_timer;
static void nv2a_kick_open(void)
{
    s_kick_ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    s_kick_timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                          TIMER_ALL_ACCESS);
    if (!s_kick_timer) s_kick_timer = CreateWaitableTimerExW(NULL, NULL, 0, TIMER_ALL_ACCESS);
}
static void nv2a_kick_signal(void)
{
    if (s_kick_ev) SetEvent(s_kick_ev);
}
/* Sleep up to us microseconds, or until kicked. Returns 1 if kicked. */
static int nv2a_ack_wait(long us)
{
    HANDLE h[2];
    LARGE_INTEGER due;
    due.QuadPart = -(LONGLONG)us * 10;          /* relative, in 100 ns */
    if (!s_kick_ev || !s_kick_timer || !SetWaitableTimer(s_kick_timer, &due, 0, NULL, NULL, FALSE)) {
        Sleep(1);                               /* no handles: never spin */
        return 0;
    }
    h[0] = s_kick_ev;
    h[1] = s_kick_timer;
    return WaitForMultipleObjects(2, h, FALSE, INFINITE) == WAIT_OBJECT_0;
}
#else
static pthread_mutex_t s_kick_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  s_kick_cv = PTHREAD_COND_INITIALIZER;
static int s_kick_pending;
static void nv2a_kick_signal(void)
{
    pthread_mutex_lock(&s_kick_mu);
    s_kick_pending = 1;
    pthread_cond_signal(&s_kick_cv);
    pthread_mutex_unlock(&s_kick_mu);
}
/* Sleep up to us microseconds, or until kicked. Returns 1 if kicked. */
static int nv2a_ack_wait(long us)
{
    struct timespec ts;
    int kicked;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_nsec += us * 1000L;
    while (ts.tv_nsec >= 1000000000L) { ts.tv_nsec -= 1000000000L; ts.tv_sec++; }
    pthread_mutex_lock(&s_kick_mu);
    if (!s_kick_pending)
        pthread_cond_timedwait(&s_kick_cv, &s_kick_mu, &ts);
    kicked = s_kick_pending;
    s_kick_pending = 0;
    pthread_mutex_unlock(&s_kick_mu);
    return kicked;
}
#endif
void xbox_nv2a_kick(void)
{
    if (s_kick_on < 0) { const char *e = getenv("RECOMP_NV2A_KICK"); s_kick_on = e ? atoi(e) : 1; }
    if (!s_kick_on) return;
    nv2a_kick_signal();
}
void xbox_nv2a_hurry(int on)
{
    if (s_kick_on < 0) { const char *e = getenv("RECOMP_NV2A_KICK"); s_kick_on = e ? atoi(e) : 1; }
    if (!s_kick_on) return;
    s_hurry = on;
    if (on) xbox_nv2a_kick();   /* out of its sleep now, not at the end of it */
}
#else
void xbox_nv2a_kick(void) { }
void xbox_nv2a_hurry(int on) { (void)on; }
#endif

/*
 * The title and the GPU at the same time.
 *
 * On the console the flush bit above clears in well under a microsecond,
 * whatever the GPU is drawing: KickOff hands the push buffer over and the
 * title goes on to the next thing. Here it was cleared by the thread that
 * draws, at the top of its loop, so a kick waited until everything kicked
 * before it had been drawn. The two threads took turns: a frame cost the
 * game's work and the drawing one after the other, on two cores of which one
 * was always spinning -- with the guest lock held, so the sound's threads
 * waited as well. In 99th Street's first square, 1020 draws a frame, the game
 * thread spent 70% of its time there.
 *
 * With this on, the title's side does not wait for the bit at all (the
 * wrappers on KickOff and the flush, port/recomp_manual.c), and what kept the
 * two apart by accident is said properly instead:
 *   - GET moves as the commands before it are drawn, not when PUT is seen.
 *     D3D keeps its writes behind GET as the ring comes round; told early, it
 *     could write over commands not read yet (nv2a_pb_scan_get).
 *   - PUT is read after everything written before it (acquire), and a fence is
 *     written after everything read before it (release, nv2a_pb_exec.c): the
 *     title rewrites a dynamic buffer as soon as it sees its fence, and an Arm
 *     core may otherwise put either in the other order.
 *
 * On for Android, where it was measured; RECOMP_NV2A_ASYNC=1 turns it on
 * elsewhere, 0 off. Only with the pushbuffer executor: nothing else ever
 * moves GET.
 */
int xbox_nv2a_async(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_NV2A_ASYNC");
#if defined(__ANDROID__)
        on = e ? atoi(e) != 0 : 1;
#else
        on = e ? atoi(e) != 0 : 0;
#endif
        if (!getenv("RECOMP_PB_EXEC")) on = 0;
    }
    return on;
}

/*
 * NV2A busy-bit acknowledgement.
 *
 * D3D8 talks to the GPU through set-a-bit / wait-for-hardware-to-clear-it
 * handshakes. Against plain RAM the bit is set and nothing ever clears it, so
 * the title spins forever. Halo hangs in the push-buffer kick at 0x001EF930:
 *
 *     mov  [eax+0x100410], edx     ; set 0x10000
 *   L: test [eax+0x100410], 0x10000
 *     jne  L                       ; wait for the GPU
 *
 * Clearing those bits from a thread is not a hack around the handshake, it is
 * the handshake: on hardware the GPU clears them asynchronously, which is
 * exactly what this does. Work that would have been submitted is being done by
 * the D3D11 layer instead, so acknowledging immediately is honest.
 *
 * Only registers listed here are touched. Blanket-zeroing the aperture would
 * also wipe registers holding real state.
 *
 * ponytail: table-driven, extend as more handshakes turn up. A spin on a bit
 * that is not listed still hangs -- run the title and the watchdog sample will
 * name the register.
 */
static const struct { uint32_t offset; uint32_t busy_mask; } NV2A_ACK[] = {
    { 0x100410, 0x00010000u },  /* PFB flush kick, Halo 0x001EF930 */

    /* Interrupt status registers. These are write-1-to-clear on hardware, so
     * an ISR "clearing" one writes the pending bit back -- against plain RAM
     * that sets it instead, the interrupt stays pending forever, and the
     * service routine re-enters until the stack is gone. Halo dies exactly
     * that way: CMiniport::ServiceGrInterrupt writes 0x1000 to PGRAPH_INTR to
     * acknowledge, reads it back still pending, and recurses into a native
     * stack overflow.
     *
     * Holding them at zero is correct rather than convenient for every source
     * nothing here raises. The vertical blank is the exception -- the runtime
     * does raise that one -- so PMC_INTR_0 and PCRTC_INTR_0 are handled by
     * vblank_intr_tick() below instead of being wiped from here. */
    { 0x001100, 0xFFFFFFFFu },  /* PBUS_INTR_0   */
    { 0x002100, 0xFFFFFFFFu },  /* PFIFO_INTR_0  */
    { 0x400100, 0xFFFFFFFFu },  /* PGRAPH_INTR   */
};

/*
 * Bits that must always read as SET. The mirror image of the table above:
 * where an interrupt-pending bit is false because nothing raises interrupts,
 * a queue-empty bit is true because nothing is queued.
 *
 * Halo's CMiniport::TilingUpdateIdle spins until the PFIFO caches report
 * empty (0x001F5CD1). Zeroed RAM says "not empty" forever, so tile setup
 * during CDevice::InitializeFrameBuffers never completes.
 *
 * Note 0x003220 is deliberately absent -- that one exits on the bit being
 * CLEAR, which zeroed memory already gives.
 */
static const struct { uint32_t offset; uint32_t idle_mask; } NV2A_IDLE[] = {
    { 0x002400, 0x00000010u },  /* PFIFO_RUNOUT_STATUS  LOW_MARK (empty) */
    { 0x003214, 0x00000010u },  /* PFIFO_CACHE1_STATUS  LOW_MARK (empty) */
};

/*
 * PFIFO channel DMA pointers. Software writes DMA_PUT and spins until the GPU
 * advances DMA_GET to match -- "you have consumed everything I submitted".
 * Halo's wait is at 0x001F3948:
 *
 *   L: call BusyLoop
 *      ecx = [[dev+0x2304] + 0x44]   ; DMA_GET
 *      edx = [dev]                   ; DMA_PUT
 *      test (edx ^ ecx), 0xfffffff
 *      jne L
 *
 * [dev+0x2304] is 0xFD800000, so the channel's USER area sits at aperture
 * offset 0x800000 and the two pointers are at +0x40 / +0x44. Copying PUT to
 * GET is the acknowledgement; the commands are not executed from the push
 * buffer here -- the D3D11 layer draws -- so reporting them consumed is the
 * truthful answer.
 *
 * This was written once, removed, and restored. It was removed because
 * [dev+0x2304] read as 0x0080F7FF, i.e. no register to acknowledge -- but that
 * garbage was a downstream symptom of ordinal 47 having no stdcall arg size,
 * which walked esp 8 bytes off and made D3D initialise the DMA channel with
 * `this` = 1. With that fixed the pointer is correct and so is this.
 */
#define NV2A_USER_DMA_PUT 0x800040u
#define NV2A_USER_DMA_GET 0x800044u

/*
 * Waiting for the GPU, running beside it.
 *
 * In turns, a fence the title asked about had nearly always passed: every kick
 * had waited already. Side by side the title does get ahead -- every frame,
 * where the drawing is the longer half -- and waits for a fence as it does on
 * the console. D3D's own wait (sub_00191440) either spins on the semaphore,
 * with the guest lock held, or asks for a software method and sleeps until the
 * interrupt for it comes: six thousand emulated interrupts in ninety seconds
 * of 99th Street, where there had been one, each through the path that froze
 * the game for good before 0.5.10 whenever one was lost.
 *
 * So the wait is done here first: asleep, the guest lock given up as a kernel
 * wait gives it up, woken by the executor as it writes the fence. D3D's
 * then finds the fence passed and returns. Should the GPU run out of work with
 * the fence still ahead, this returns and D3D does what it would have done.
 * A wake-up cannot be lost for long: each sleep is a millisecond at most.
 */
#if !defined(_WIN32)
static pthread_mutex_t s_fence_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  s_fence_cv = PTHREAD_COND_INITIALIZER;
static int s_fence_waiting;
static unsigned long s_fence_waits, s_fence_idle;

void xbox_nv2a_fence_written(void)
{
    /* The fence is stored before this is read, and a waiter says it waits
     * before it reads the fence: one of the two sees the other. */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (!__atomic_load_n(&s_fence_waiting, __ATOMIC_RELAXED)) return;
    pthread_mutex_lock(&s_fence_mu);
    pthread_cond_broadcast(&s_fence_cv);
    pthread_mutex_unlock(&s_fence_mu);
}

void xbox_nv2a_fence_wait(const uint32_t *sem, uint32_t now, uint32_t t)
{
    extern int  xbox_guest_lock_drop(void);
    extern void xbox_guest_lock_retake(int held);
    const uint32_t *put, *get;
    int held;
    /* As D3D compares them: how far behind `now` each is. */
#define FENCE_AHEAD() (now - t < now - __atomic_load_n(sem, __ATOMIC_ACQUIRE))
    if (!g_nv2a_memory || !FENCE_AHEAD()) return;
    put = (const uint32_t *)((const char *)g_nv2a_memory + NV2A_USER_DMA_PUT);
    get = (const uint32_t *)((const char *)g_nv2a_memory + NV2A_USER_DMA_GET);
    held = xbox_guest_lock_drop();
    pthread_mutex_lock(&s_fence_mu);
    s_fence_waits++;
    __atomic_fetch_add(&s_fence_waiting, 1, __ATOMIC_SEQ_CST);
    while (FENCE_AHEAD()) {
        struct timespec ts;
        if (__atomic_load_n(get, __ATOMIC_ACQUIRE) == __atomic_load_n(put, __ATOMIC_ACQUIRE)) {
            if (FENCE_AHEAD()) s_fence_idle++;
            break;
        }
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 1000000L;
        if (ts.tv_nsec >= 1000000000L) { ts.tv_nsec -= 1000000000L; ts.tv_sec++; }
        pthread_cond_timedwait(&s_fence_cv, &s_fence_mu, &ts);
    }
    __atomic_fetch_sub(&s_fence_waiting, 1, __ATOMIC_SEQ_CST);
    if ((s_fence_waits & (s_fence_waits - 1)) == 0 && s_fence_waits >= 1024)
        fprintf(stderr, "  [NV2A] the title waited for the GPU %lu times so far (%lu left to D3D)\n",
                s_fence_waits, s_fence_idle);
    pthread_mutex_unlock(&s_fence_mu);
    xbox_guest_lock_retake(held);
#undef FENCE_AHEAD
}
#else
void xbox_nv2a_fence_written(void) { }
void xbox_nv2a_fence_wait(const uint32_t *sem, uint32_t now, uint32_t t) { (void)sem; (void)now; (void)t; }
#endif

/*
 * Free-running counters in the MCPX aperture.
 *
 * Some hardware registers are clocks, not flags: software reads them and waits
 * until the value passes a target. Against zeroed RAM the value never moves and
 * the wait is forever. DirectSound's CMcpxCore::SetupVoiceProcessor spins on
 * the APU sample counter at 0xFE820010 exactly this way, which is where Halo
 * stopped once input initialisation started working.
 *
 * Ticking it is the honest model: on hardware this counter advances on its own
 * whether or not anything is listening.
 *
 * ponytail: the rate is "as fast as this thread loops", not 48 kHz. Nothing
 * paces audio off it yet. Derive it from a real clock if timing starts to
 * matter.
 */
static const uint32_t MCPX_COUNTERS[] = {
    0x020010,   /* APU GP sample counter, DirectSound SetupVoiceProcessor */
};

static void *g_mcpx_regs = NULL;
/* Set when the APU's registers are unmapped so they can be routed to the
 * emulated APU. Once that happens they are no longer plain memory, and the
 * counter ticking below must leave them alone -- writing through the pointer
 * faults, and the emulated APU owns those registers anyway. */
static int g_apu_mmio_trapped = 0;

/*
 * GPU completion fences the title waits on in guest memory rather than in the
 * aperture. See xbox_Nv2aMirrorFence in the header for why this is the same
 * acknowledgement the NV2A_ACK table makes, and why the address has to be
 * followed through the device struct instead of being a constant.
 */
#define XBOX_MAX_FENCE_MIRRORS 4

static struct {
    uint32_t device_ptr_va;
    uint32_t put_off;
    uint32_t get_ptr_off;
} g_fence_mirrors[XBOX_MAX_FENCE_MIRRORS];
static int g_fence_mirror_count = 0;

int xbox_Nv2aMirrorFence(uint32_t device_ptr_va,
                         uint32_t put_off, uint32_t get_ptr_off)
{
    if (g_fence_mirror_count >= XBOX_MAX_FENCE_MIRRORS)
        return -1;
    g_fence_mirrors[g_fence_mirror_count].device_ptr_va = device_ptr_va;
    g_fence_mirrors[g_fence_mirror_count].put_off = put_off;
    g_fence_mirrors[g_fence_mirror_count].get_ptr_off = get_ptr_off;
    g_fence_mirror_count++;
    fprintf(stderr, "  NV2A fence mirror: device at 0x%08X,"
            " PUT +0x%X -> *(GET +0x%X)\n",
            device_ptr_va, put_off, get_ptr_off);
    return 0;
}

/* A guest address is usable only once the window is mapped and it lands
 * inside it; the chain is followed fresh every poll because the title may not
 * have built it yet. */
static int fence_readable(uint32_t va, uint32_t bytes)
{
    /* Page zero is unmapped, so the bound is the first mapped page rather than
     * just "not null": the device pointer is zero until the title creates the
     * device, and this thread polls from before that. Rejecting only 0 let
     * dev + get_ptr_off through as 0x34 and faulted on the very first tick. */
    if (g_memory_base == NULL || va < XBOX_FS_BASE)
        return 0;
    /* The contiguous window is mapped separately and sits far above the main
     * range, so a size check against g_memory_size rejects it. The fence a
     * title waits on is exactly the kind of block that lives there --
     * MmAllocateContiguousMemory is where a GPU-written semaphore comes
     * from -- so a chain ending in that window has to be followed, not
     * discarded. */
    if (va >= XBOX_CONTIG_BASE
            && (uint64_t)va + bytes <= (uint64_t)XBOX_CONTIG_BASE + XBOX_CONTIG_SIZE)
        return g_contig_memory != NULL;
    return (size_t)va + bytes <= g_memory_size;
}

/*
 * Two counters inside the device, one of which the GPU owns.
 *
 * D3D's swap throttle is a pair: the title bumps "frames submitted" itself and
 * waits for "frames completed", which on hardware only the GPU moves. The Xbox
 * dashboard's is exactly that, at guest 0x000AF121 --
 *
 *     eax = [esi+0x2518]        ; completed
 *     ecx = [esi+0x2B60]        ; submitted
 *     ecx = ecx - eax
 *     if (ecx < 2) proceed      ; else spin on a 400-iteration delay loop
 *
 * -- and with nothing moving completed it spins there forever once two frames
 * are outstanding. That delay loop was 99.8 million of the dashboard's calls,
 * against 35 thousand for the next function down.
 *
 * This differs from xbox_Nv2aFrameCounter, which advances a counter on a 60 Hz
 * clock, in the way that matters for this pair: a free-running counter can
 * pass submitted, and then submitted - completed underflows to about four
 * billion, which is >= 2, and the spin never ends again. Mirroring cannot do
 * that, because completed is only ever whatever submitted already is.
 *
 * It is also simply true here. The pushbuffer is executed at submit, so by the
 * time the title asks whether the frame is finished, it is.
 */
#define XBOX_MAX_COUNTER_MIRRORS 4

static struct {
    uint32_t device_ptr_va;
    uint32_t src_off, dst_off;
} g_counter_mirrors[XBOX_MAX_COUNTER_MIRRORS];
static int g_counter_mirror_count = 0;

int xbox_Nv2aMirrorCounter(uint32_t device_ptr_va,
                           uint32_t src_off, uint32_t dst_off)
{
    if (g_counter_mirror_count >= XBOX_MAX_COUNTER_MIRRORS)
        return -1;
    g_counter_mirrors[g_counter_mirror_count].device_ptr_va = device_ptr_va;
    g_counter_mirrors[g_counter_mirror_count].src_off = src_off;
    g_counter_mirrors[g_counter_mirror_count].dst_off = dst_off;
    g_counter_mirror_count++;
    fprintf(stderr, "  NV2A counter mirror: device at 0x%08X,"
            " +0x%X -> +0x%X\n", device_ptr_va, src_off, dst_off);
    return 0;
}

static void counter_mirrors_tick(void)
{
    for (int i = 0; i < g_counter_mirror_count; i++) {
        uint32_t dev;

        if (!fence_readable(g_counter_mirrors[i].device_ptr_va, 4))
            continue;
        dev = *(volatile uint32_t *)((uintptr_t)g_counter_mirrors[i].device_ptr_va
                                     + g_memory_offset);
        if (!fence_readable(dev + g_counter_mirrors[i].src_off, 4)
                || !fence_readable(dev + g_counter_mirrors[i].dst_off, 4))
            continue;
        {
            volatile uint32_t *dst =
                (volatile uint32_t *)((uintptr_t)(dev + g_counter_mirrors[i].dst_off)
                                      + g_memory_offset);
            uint32_t src =
                *(volatile uint32_t *)((uintptr_t)(dev + g_counter_mirrors[i].src_off)
                                       + g_memory_offset);
            if (*dst != src)
                *dst = src;
        }
    }
}

/*
 * Frame counters the title polls to pace itself.
 *
 * D3D keeps a swap count inside the device and bumps it once per presented
 * frame; a title that wants to wait a frame reads it and spins until it moves.
 * Wreckless does exactly that at guest 0x000DC5E0 -- "loop while the counter
 * has advanced by less than 2" -- so a counter that never moves is not a
 * dropped frame, it is a hang with a full asset load behind it.
 *
 * Nothing here presents, so nothing would ever move it. Advancing it on a
 * clock is what makes the wait terminate, and 60 Hz is the rate the title
 * expects the display to run at. Followed through the device pointer for the
 * same reason the fence is: the device is allocated at runtime.
 */
#define XBOX_MAX_FRAME_COUNTERS 4
#define XBOX_FRAME_PERIOD_MS    16      /* ~60 Hz */

static struct {
    uint32_t device_ptr_va;
    uint32_t counter_off;
} g_frame_counters[XBOX_MAX_FRAME_COUNTERS];
static int   g_frame_counter_count = 0;
static DWORD g_frame_counter_last_ms = 0;

int xbox_Nv2aFrameCounter(uint32_t device_ptr_va, uint32_t counter_off)
{
    if (g_frame_counter_count >= XBOX_MAX_FRAME_COUNTERS)
        return -1;
    g_frame_counters[g_frame_counter_count].device_ptr_va = device_ptr_va;
    g_frame_counters[g_frame_counter_count].counter_off   = counter_off;
    g_frame_counter_count++;
    fprintf(stderr, "  Frame counter: device at 0x%08X, count +0x%X @ %d Hz\n",
            device_ptr_va, counter_off, 1000 / XBOX_FRAME_PERIOD_MS);
    return 0;
}

static void frame_counters_tick(void)
{
    DWORD now = GetTickCount();
    int i;

    if (!g_frame_counter_count)
        return;
    if (g_frame_counter_last_ms
            && (now - g_frame_counter_last_ms) < XBOX_FRAME_PERIOD_MS)
        return;
    g_frame_counter_last_ms = now;

    for (i = 0; i < g_frame_counter_count; i++) {
        uint32_t dev;

        if (!fence_readable(g_frame_counters[i].device_ptr_va, 4))
            continue;
        dev = *(volatile uint32_t *)((uintptr_t)g_frame_counters[i].device_ptr_va
                                     + g_memory_offset);
        if (!fence_readable(dev + g_frame_counters[i].counter_off, 4))
            continue;
        *(volatile uint32_t *)((uintptr_t)(dev + g_frame_counters[i].counter_off)
                               + g_memory_offset) += 1;
    }
}

static void fence_mirrors_tick(void)
{
    /* RECOMP_FENCE_MIRROR=0: leave the fence block to the pushbuffer
     * executor, which writes BACK_END_WRITE_SEMAPHORE_RELEASE values into it
     * when it reaches them. Mirroring PUT on top of that would answer every
     * fence "done" before the work behind it had been read -- which is what
     * let JSRF rewrite its dynamic buffers under the renderer. */
    { static int on = -1;
      if (on < 0) { const char *e = getenv("RECOMP_FENCE_MIRROR");
                    /* Off by default whenever the executor is running: it
                     * writes the real semaphores. On for a run without it,
                     * where nothing else would ever complete a fence. */
                    on = e ? atoi(e) : (getenv("RECOMP_PB_EXEC") ? 0 : 1); }
      if (!on) return; }
    for (int i = 0; i < g_fence_mirror_count; i++) {
        uint32_t dev, get_ptr;

        if (!fence_readable(g_fence_mirrors[i].device_ptr_va, 4))
            continue;
        dev = *(volatile uint32_t *)((uintptr_t)g_fence_mirrors[i].device_ptr_va
                                     + g_memory_offset);
        if (!fence_readable(dev + g_fence_mirrors[i].get_ptr_off, 4)
                || !fence_readable(dev + g_fence_mirrors[i].put_off, 4))
            continue;
        get_ptr = *(volatile uint32_t *)((uintptr_t)(dev + g_fence_mirrors[i].get_ptr_off)
                                         + g_memory_offset);
        if (!fence_readable(get_ptr, 4))
            continue;
        {
            volatile uint32_t *fence =
                (volatile uint32_t *)((uintptr_t)get_ptr + g_memory_offset);
            uint32_t put =
                *(volatile uint32_t *)((uintptr_t)(dev + g_fence_mirrors[i].put_off)
                                       + g_memory_offset);
            /* RECOMP_PB_SEMLOG=1: where the block is and what is in it,
             * so the semaphore offsets the executor logs can be matched
             * against it. Once a second. */
            { static int lg = -1; static DWORD last;
              if (lg < 0) lg = getenv("RECOMP_PB_SEMLOG") ? 1 : 0;
              if (lg && GetTickCount() - last > 1000) { int k; last = GetTickCount();
                  fprintf(stderr, "  [SEM] fence block at VA 0x%08X (dev 0x%08X put 0x%08X):", get_ptr, dev, put);
                  for (k = 0; k < 24; k++) fprintf(stderr, " %08X", fence[k]);
                  fprintf(stderr, "\n"); fflush(stderr); } }
            if (*fence != put)
                *fence = put;
        }
    }
}

static int s_nv2a_trace = 0;

/* The display framebuffer, as reported by AvSetDisplayMode. Checksummed once a
 * second so a run can answer the only question that matters before building a
 * presenter: is the guest putting pixels anywhere at all, and do they change
 * from frame to frame. */
static uint32_t s_fb_va, s_fb_pitch, s_fb_height = 480;

void xbox_SetDisplayFramebuffer(uint32_t fb_va, uint32_t pitch)
{
    s_fb_va = fb_va;
    s_fb_pitch = pitch;
}

/* Where the title last said its framebuffer is, for anything that wants to read
 * guest pixels directly. There was only a setter, so every such reader carried
 * its own hardcoded address instead -- and a title that moves its framebuffer
 * (which is most of them, once it owns one) left that constant pointing at
 * uninitialised memory. A dump taken there is not empty, it is noise, which
 * reads as "the title drew garbage" rather than "you read the wrong page".
 *
 * This is the resolved address, not the physical one AvSetDisplayMode states:
 * the caller resolves before storing, because a physical framebuffer address
 * read directly lands in the loaded image. Getting that wrong is the same bug
 * twice over -- once in the probe below, once in a caller of this. */
uint32_t xbox_GetDisplayFramebuffer(uint32_t *pitch)
{
    if (pitch)
        *pitch = s_fb_pitch;
    return s_fb_va;
}

static void framebuffer_probe_tick(void)
{
    static DWORD last_ms;
    static uint32_t last_sum;
    DWORD now = GetTickCount();
    uint32_t sum = 0, nonzero = 0, i, n;
    const uint32_t *p;

    if (!s_nv2a_trace || !s_fb_va || !s_fb_pitch)
        return;
    if (last_ms && (now - last_ms) < 1000)
        return;
    last_ms = now;
    if ((size_t)s_fb_va + s_fb_pitch * s_fb_height > g_memory_size)
        return;
    p = (const uint32_t *)((uintptr_t)s_fb_va + g_memory_offset);
    n = (s_fb_pitch * s_fb_height) / 4;
    for (i = 0; i < n; i++) {
        sum = sum * 33u + p[i];
        if (p[i]) nonzero++;
    }
    fprintf(stderr, "  [FB] 0x%08X sum=%08X nonzero=%u/%u %s\n",
            s_fb_va, sum, nonzero, n,
            sum != last_sum ? "CHANGED" : "same");
    last_sum = sum;
    fflush(stderr);
}

/* How the GPU's PGRAPH interrupt status is shared with the timer thread, which
 * raises the software methods (kernel_pgraph_tick) and runs the title's
 * handler for them (its DPC): set once, before the ack thread and the keeper
 * start (xbox_Nv2aAckStart). g_pgraph_owned: the title's handler acknowledges
 * PGRAPH itself (nv2a_title_acks_pgraph), so PMC_INTR_0's PGRAPH bit is the
 * timer thread's alone. g_pgraph_as_before: RECOMP_PGRAPH_ACK=1, both
 * registers acknowledged as before 0.5.10. */
static int g_pgraph_init, g_pgraph_owned, g_pgraph_as_before;
static void pgraph_ack_init(void)
{
    extern int nv2a_title_acks_pgraph(void);
    const char *e;
    if (g_pgraph_init) return;
    e = getenv("RECOMP_PGRAPH_ACK");
    g_pgraph_as_before = e && atoi(e) == 1;
    g_pgraph_owned = nv2a_title_acks_pgraph() && !g_pgraph_as_before;
    g_pgraph_init = 1;
}

/* The vertical-blank interrupt, acknowledged the way the hardware does.
 *
 * This was the whole of the music fault. The runtime raises a vblank sixty
 * times a second: it sets PCRTC_INTR_0's VBLANK bit and PMC_INTR_0's PCRTC
 * bit, then calls the title's interrupt service routine, which queues a DPC
 * and returns. The DPC -- running later, on the timer thread -- reads
 * PMC_INTR_0 to find out which unit interrupted, and only then signals the
 * device's vertical-blank event.
 *
 * Between those two steps sat this thread, wiping both registers to zero
 * every 200 us. So the DPC ran fifty-nine times a second and found nothing
 * pending fifty-seven of them. D3DDevice_BlockUntilVerticalBlank, which waits
 * on that event with no timeout, returned one to three times a second, and
 * the two threads parked in it -- one of them CRI's ADX server -- ran at that
 * rate too. A music stream that must be refilled thirty-eight times a second
 * was refilled twice, which is why the title's own decoder produced correct
 * audio in the wrong order.
 *
 * Both registers are write-1-to-clear on hardware and plain RAM here, so the
 * title's acknowledging write cannot be seen as a clear. It can be seen as a
 * write: it stores the register whole, as 1, so the marker bit the raise sets
 * is gone afterwards. Pending while the marker is there, acknowledged when it
 * is not -- and the acknowledgement de-asserts PMC_INTR_0's PCRTC bit, which
 * is what the handler's own spin loop is waiting for.
 */
/* 1 if it completed a vblank the title had acknowledged. */
static int vblank_intr_tick(volatile uint32_t *regs)
{
    volatile uint32_t *pcrtc = (volatile uint32_t *)((char *)regs + 0x600100);
    volatile uint32_t *pmc   = (volatile uint32_t *)((char *)regs + 0x000100);
    uint32_t v = *pcrtc;

    if (!g_pgraph_init) pgraph_ack_init();
    if (v & NV2A_VBLANK_PENDING_TAG)
        return 0;                     /* raised, not yet acknowledged */

    /* Acknowledged (or never raised): complete it. A PGRAPH software method
     * still with the title keeps its bit (see kernel_pgraph_tick).
     *
     * Two threads do this now (the ack thread and the keeper, below), while
     * a third raises the next vblank: each register is changed only if it
     * still holds what was read, and PMC_INTR_0 only while no vblank is
     * pending -- so a vblank raised in between is never wiped with the one
     * before it. One that loses the race is completed on the next pass. */
    if (v && !__sync_bool_compare_and_swap((uint32_t *)pcrtc, v, 0u))
        return 0;
    {
        uint32_t m = *pmc;
        if (m && !(*pcrtc & NV2A_VBLANK_PENDING_TAG)) {
            extern int xbox_nv2a_swm_in_flight(void);
            /* PGRAPH's bit is left as it was found when it is the timer
             * thread's (g_pgraph_owned): the handler's wrapper clears it
             * there. Cleared here whenever no software method was in flight,
             * it could be the next one's: one finished and the next raised
             * between that question and this swap -- a thread held up at the
             * wrong instruction -- and the swap still found the value it had
             * read, and wiped the new bit. */
            uint32_t want = (g_pgraph_owned || xbox_nv2a_swm_in_flight()) ? (m & (1u << 12)) : 0u;
            if (want != m) (void)__sync_bool_compare_and_swap((uint32_t *)pmc, m, want);
        }
    }
    return v != 0;
}

/* The same, for code that keeps this thread away from its loop.
 *
 * The title's vblank handler (a DPC, so it holds the guest lock) writes its
 * acknowledgement and then spins until PMC_INTR_0 says the PCRTC is quiet,
 * which here happens only when vblank_intr_tick() next runs. The renderer's
 * frame pacing sleeps on this thread for up to a frame at every flip, and for
 * all of that sleep the handler spun and every guest thread that wanted the
 * lock -- the game's sound calls, DirectSound's own thread -- waited behind
 * it. Worst on black and loading screens, where a whole frame is sleep: the
 * lock was held for most of each second and a vblank in four was lost.
 * frame_pace() calls this between short sleeps so the wait is under a
 * millisecond. */
static volatile long long s_ack_top_ms;   /* the ack thread last at the top of its loop */
void xbox_nv2a_vblank_service(void)
{
    if (g_nv2a_memory) vblank_intr_tick((volatile uint32_t *)g_nv2a_memory);
    s_ack_top_ms = (long long)GetTickCount64();
}

/*
 * The keeper: what must not wait for the picture.
 *
 * The ack thread is also the GPU -- it runs the pushbuffer -- and while it is
 * inside one (a shader being compiled, a frame of eight hundred draws on a
 * phone) it is not at the top of its loop, where two things that have nothing
 * to do with drawing were done: ending the title's vblank handler's spin
 * (vblank_intr_tick; the handler holds the guest lock at raised IRQL until
 * then) and moving KeTickCount. So every long frame stopped every guest
 * thread for as long as it lasted, the ADX thread that streams the music and
 * the voices among them: a 200 ms shader build was 200 ms in which the music
 * ring was not refilled, and the sound stuttered with the picture.
 *
 * This thread moves KeTickCount whenever the ack thread has been away for more
 * than 2 ms, and nothing else: GET, the fences and the busy bits still say
 * where the GPU really is. A wait of 100 ms or more is written to the log, the
 * first fifty times.
 *
 * The vblank it ends at every pass, a millisecond apart, the ack thread about
 * or not: the ack thread comes round between pushbuffer runs and frame
 * pacing's slices, a few milliseconds apart at best, and for all of them the
 * handler spun with the guest lock, with the threads that make the sound
 * waiting behind it every frame.
 * RECOMP_ACK_KEEPER=2: only while the ack thread is away, as before; =0 no
 * keeper.
 */
static HANDLE g_nv2a_keeper_thread = NULL;
static int g_keeper_every = 1;              /* 0: RECOMP_ACK_KEEPER=2 (where it starts) */
static DWORD WINAPI nv2a_keeper_thread(LPVOID param)
{
    volatile uint32_t *regs = (volatile uint32_t *)param;
    long long away_from = 0, last_top = 0;
    unsigned long ended = 0, said = 0;
    while (!InterlockedCompareExchange(&g_nv2a_ack_stop, 0, 0)) {
        long long now = (long long)GetTickCount64(), top = s_ack_top_ms;
        int away;
        if (top != last_top) {                 /* the ack thread came round again */
            if (away_from && top - away_from >= 100 && said < 50) {
                said++;
                fprintf(stderr, "  [NV2A] the GPU thread was busy for %lld ms; the title's vblank "
                        "wait ended %lu times meanwhile, without it\n", top - away_from, ended);
            }
            away_from = 0;
            ended = 0;
            last_top = top;
        }
        away = top && now - top > 2;
        if (away || g_keeper_every) {
            int done = vblank_intr_tick(regs);
            if (away) ended += (unsigned long)done;
        }
        if (away) {
            if (!away_from) away_from = top;
            *(volatile uint32_t *)((uintptr_t)(XBOX_KERNEL_DATA_BASE + KDATA_TICK_COUNT)
                                   + g_memory_offset) = GetTickCount();
        }
#if defined(_WIN32)
        Sleep(1);                           /* 1-2 ms at the 1 ms timer main.c asks for */
#else
        { struct timespec ts = { 0, 1000000L }; nanosleep(&ts, NULL); }
#endif
    }
    return 0;
}

static DWORD WINAPI nv2a_ack_thread(LPVOID param)
{
    volatile uint32_t *regs = (volatile uint32_t *)param;
    if (xbox_nv2a_async()) {
        extern void nv2a_pb_scan_get(volatile uint32_t *);
        nv2a_pb_scan_get((volatile uint32_t *)((char *)regs + NV2A_USER_DMA_GET));
        fprintf(stderr, "  [NV2A] the title and the GPU run side by side (RECOMP_NV2A_ASYNC=0: in turns)\n");
    }
    while (!InterlockedCompareExchange(&g_nv2a_ack_stop, 0, 0)) {
        s_ack_top_ms = (long long)GetTickCount64();
        vblank_intr_tick(regs);
        for (size_t i = 0; i < sizeof(NV2A_ACK) / sizeof(NV2A_ACK[0]); i++) {
            volatile uint32_t *r =
                (volatile uint32_t *)((char *)regs + NV2A_ACK[i].offset);
            extern int xbox_nv2a_swm_in_flight(void);
            /* A software method the title has not acknowledged yet keeps its
             * PGRAPH status: the handler is about to read it.
             *
             * The register is read first and asked about after, and only what
             * was read is cleared, by compare-and-swap. The timer thread marks
             * a method in flight before it sets the bit (kernel_pgraph_tick),
             * so one raised in between is either seen in flight here or makes
             * the swap fail. Asked first and cleared after, as before 0.5.10
             * (RECOMP_PGRAPH_ACK=1), a method raised between the two had its
             * bit wiped: the handler found nothing, never acknowledged it, and
             * no software method was raised again -- the make-space wait at
             * 0x0019151B, for good. */
            if (NV2A_ACK[i].offset == 0x400100u && !g_pgraph_as_before) {
                uint32_t v = __atomic_load_n((uint32_t *)r, __ATOMIC_ACQUIRE);
                if ((v & NV2A_ACK[i].busy_mask) && !xbox_nv2a_swm_in_flight())
                    (void)__sync_bool_compare_and_swap((uint32_t *)r, v, v & ~NV2A_ACK[i].busy_mask);
                continue;
            }
            if (NV2A_ACK[i].offset == 0x400100u && xbox_nv2a_swm_in_flight())
                continue;
            if (*r & NV2A_ACK[i].busy_mask) {
                *r &= ~NV2A_ACK[i].busy_mask;
            }
        }
        for (size_t i = 0; i < sizeof(NV2A_IDLE) / sizeof(NV2A_IDLE[0]); i++) {
            volatile uint32_t *r =
                (volatile uint32_t *)((char *)regs + NV2A_IDLE[i].offset);
            if ((*r & NV2A_IDLE[i].idle_mask) != NV2A_IDLE[i].idle_mask) {
                *r |= NV2A_IDLE[i].idle_mask;
            }
        }
        {
            volatile uint32_t *put =
                (volatile uint32_t *)((char *)regs + NV2A_USER_DMA_PUT);
            volatile uint32_t *get =
                (volatile uint32_t *)((char *)regs + NV2A_USER_DMA_GET);
            /* Running beside the title, GET moves with the drawing instead
             * (xbox_nv2a_async). */
            if (!xbox_nv2a_async() && *get != *put) {
                *get = *put;
            }
        }
        fence_mirrors_tick();
        counter_mirrors_tick();
        frame_counters_tick();
        framebuffer_probe_tick();

        /* Which framebuffer the display would be scanning out.
         *
         * PCRTC_START holds the address the CRTC reads pixels from, so
         * whatever the title last set there is the frame it believes is on
         * screen. Nothing here scans out, so this is the one place that says
         * whether the guest is producing an image at all -- and where it is.
         * Gated, because it is a bring-up question, not a runtime one. */
        if (s_nv2a_trace) {
            /* Is the title submitting GPU work at all? PUT is where the
             * title's pushbuffer writer has got to; if it never moves, nothing
             * is being drawn and the missing piece is upstream of the GPU. */
            static DWORD  last_put_ms;
            static uint32_t last_put;
            DWORD now_ms = GetTickCount();
            uint32_t put = __atomic_load_n((uint32_t *)((char *)regs + NV2A_USER_DMA_PUT),
                                           __ATOMIC_ACQUIRE);
            if (put != last_put || (now_ms - last_put_ms) > 2000) {
                int idle = put == last_put, reported = 0;
                /* Survey the segment the title just submitted, once. */
                {
                    extern uint32_t nv2a_pb_scan(uint32_t, uint32_t);
                    extern void nv2a_pb_scan_report(void);
                    static DWORD last_report;

                    /* DMA_PUT holds a PHYSICAL address -- Xbox D3D writes
                     * `VA & 0x0FFFFFFF` and reads the GPU's position back as
                     * `GET | 0x80000000`. nv2a_pb_scan reads guest VAs, so
                     * handing it the raw register value pointed it at low
                     * memory: for the Xbox Dashboard, whose pushbuffer is at
                     * 0x80001000, PUT reads 0x1000 and the survey walked the
                     * fake TIB. It reported a plausible-looking inventory of
                     * nothing, which is worse than reporting none -- the
                     * conclusion drawn was "the title submits no methods"
                     * while it was submitting them the whole time.
                     *
                     * The contiguous window IS the physical-address view, so
                     * OR-ing its base is the documented round trip, not a
                     * guess. */
                    if (last_put && put > last_put) {
                        nv2a_pb_scan(XBOX_CONTIG_BASE | (last_put & 0x0FFFFFFFu),
                                     XBOX_CONTIG_BASE | (put      & 0x0FFFFFFFu));
                    } else if (last_put && put < last_put) {
                        /* The ring wrapped: PUT went back to its start.
                         * The tail from the old PUT to the jump used to be
                         * skipped outright, and with it whatever the title
                         * had written there -- at worst the fence it was
                         * about to wait on. Walk the tail up to the jump,
                         * then from the jump's target to the new PUT. */
                        uint32_t from = XBOX_CONTIG_BASE | (last_put & 0x0FFFFFFFu);
                        uint32_t to   = XBOX_CONTIG_BASE | (put      & 0x0FFFFFFFu);
                        /* (The title can be most of the ring ahead when it
                         * runs beside this thread, so the tail can be, too;
                         * it ends at the jump, which is there.) */
                        uint32_t j = nv2a_pb_scan(from, from + (xbox_nv2a_async() ? 0x100000u : 0x20000u));
                        if (j) {
                            j = XBOX_CONTIG_BASE | (j & 0x0FFFFFFFu);
                            if (j < to) nv2a_pb_scan(j, to);
                        }
                    }
                    /* Periodic, because what the title submits at init is not
                     * what it submits once it is drawing a menu, and the
                     * question the survey answers is about the latter. */
                    if (now_ms - last_report > 10000) {
                        last_report = now_ms;
                        nv2a_pb_scan_report();
                        reported = 1;
                    }
                }
                last_put = put; last_put_ms = now_ms;
                if (xbox_nv2a_async())
                    __atomic_store_n((uint32_t *)((char *)regs + NV2A_USER_DMA_GET), put,
                                     __ATOMIC_RELEASE);
                /* GET as well as PUT. A title that stops submitting has either
                 * finished or is spinning on the GPU catching up, and only GET
                 * tells those apart -- D3D waits for GET to reach PUT before it
                 * reuses the buffer, so GET stuck behind PUT is the shape of a
                 * pushbuffer-full hang. Also show the same pair as the Xbox
                 * Dashboard reads them: its D3D holds a register-block pointer
                 * in its device struct rather than assuming 0xFD800000, and
                 * mirroring the wrong block leaves it spinning on a GET that
                 * never moves.
                 *
                 * Not at every kick: a title kicks a couple of thousand times
                 * a second, and one line each was 97% of a player's log (145
                 * of 150 MB in twenty minutes) and a formatted write on the
                 * GPU's own thread every time. Now with the periodic report,
                 * when nothing has been submitted for two seconds (the case
                 * the pair is for), or at every kick with RECOMP_NV2A_TRACE. */
                {
                    static int every = -1;
                    uint32_t g = *(volatile uint32_t *)
                                 ((char *)regs + NV2A_USER_DMA_GET);
                    if (every < 0) every = getenv("RECOMP_NV2A_TRACE") != NULL;
                    if (every || idle || reported) {
                        fprintf(stderr, "  [NV2A] DMA_PUT = 0x%08X  DMA_GET = "
                                "0x%08X%s\n", put, g,
                                g == put ? "" : "  (GPU behind)");
                        fflush(stderr);
                    }
                }
            } else if (xbox_nv2a_async()) {
                /* Nothing new: GET is PUT, also where the title set GET
                 * itself (a channel started over). */
                volatile uint32_t *get = (volatile uint32_t *)((char *)regs + NV2A_USER_DMA_GET);
                if (*get != put) *get = put;
            }
        }
        if (s_nv2a_trace) {
            static uint32_t last_start = 0xFFFFFFFFu;
            uint32_t start = *(volatile uint32_t *)((char *)regs + 0x600800);
            if (start != last_start) {
                last_start = start;
                fprintf(stderr, "  [NV2A] PCRTC_START = 0x%08X\n", start);
                fflush(stderr);
            }
        }

        if (g_mcpx_regs && !g_apu_mmio_trapped) {
            for (size_t i = 0; i < sizeof(MCPX_COUNTERS) / sizeof(MCPX_COUNTERS[0]); i++) {
                volatile uint32_t *c =
                    (volatile uint32_t *)((char *)g_mcpx_regs + MCPX_COUNTERS[i]);
                *c += 1;
            }
        }

        /* Advance KeTickCount. It was written once at init and left frozen,
         * which silently breaks every timeout that polls it: Halo's DHCP setup
         * waits on a tick deadline that never arrives and spins forever bringing
         * up XNet. A live clock is also just the truth -- KeTickCount ticks on
         * hardware whether or not anyone is asleep. GetTickCount() shares the
         * millisecond unit, so the rate matches. */
        *(volatile uint32_t *)((uintptr_t)(XBOX_KERNEL_DATA_BASE + KDATA_TICK_COUNT)
                               + g_memory_offset) = GetTickCount();

        /* Yield -- or actually sleep, on a host with fewer cores than the
         * runtime has busy threads. RECOMP_ACK_SLEEP_US=<n> (default 200 on
         * POSIX) keeps this thread from eating a whole core; the pushbuffer
         * ack latency it adds is well under a frame. */
        {
            static int us = -1;
            if (us < 0) {
                const char *e = getenv("RECOMP_ACK_SLEEP_US");
#if defined(_WIN32) && !defined(XBOXRECOMP_WIN_GL)
                us = e ? atoi(e) : 0;
#else
                us = e ? atoi(e) : 200;
#endif
            }
#if !defined(_WIN32) || defined(XBOXRECOMP_WIN_GL)
            if (us > 0) {
                if (s_kick_on < 0) { const char *e = getenv("RECOMP_NV2A_KICK"); s_kick_on = e ? atoi(e) : 1; }
                if (s_kick_on && s_hurry) sched_yield();
                else if (s_kick_on) nv2a_ack_wait(us);
                else { struct timespec ts = { 0, (long)us * 1000L }; nanosleep(&ts, NULL); }
            }
            else Sleep(0);
#else
            if (us > 0) { struct timespec ts = { 0, (long)us * 1000L }; nanosleep(&ts, NULL); }
            else Sleep(0);
#endif
        }
    }
    return 0;
}

static void xbox_Nv2aAckStart(void)
{
    g_nv2a_ack_stop = 0;
#if defined(_WIN32) && defined(XBOXRECOMP_WIN_GL)
    nv2a_kick_open();
#endif
    pgraph_ack_init();
    if (g_pgraph_as_before) {
        fprintf(stderr, "  [NV2A] RECOMP_PGRAPH_ACK=1: PGRAPH's interrupt status acknowledged as before 0.5.10\n");
        fflush(stderr);
    }
    g_nv2a_ack_thread = CreateThread(NULL, 0, nv2a_ack_thread,
                                     g_nv2a_memory, 0, NULL);
    if (g_nv2a_ack_thread) {
        fprintf(stderr, "  NV2A busy-bit ack: %zu register(s) acknowledged\n",
                sizeof(NV2A_ACK) / sizeof(NV2A_ACK[0]));
        { const char *e = getenv("RECOMP_ACK_KEEPER");
          g_keeper_every = !(e && atoi(e) == 2);
          if (!e || atoi(e))
              g_nv2a_keeper_thread = CreateThread(NULL, 0, nv2a_keeper_thread, g_nv2a_memory, 0, NULL); }
    }
}

/* Separate allocation for Xbox kernel address space (0x80010000+).
 * Some RenderWare code reads the kernel PE header to detect features. */
static void *g_kernel_memory = NULL;

/* Global offset accessible by recompiled code (via recomp_types.h) */
ptrdiff_t g_xbox_mem_offset = 0;

/* Bounds of the title's executable sections, from its own XBE section table.
 *
 * RECOMP_ICALL uses these to decide whether an indirect-call target is code
 * before dispatching it. This used to be a hardcoded "0x00400000..0xFE000000 is
 * not code" test, which is true for Burnout 3 -- its .text ends at 0x002CC200,
 * so everything above 0x400000 really is data -- and false for any title with
 * more code than that. Half-Life 2's .text runs to 0x005F4A6C, so the constant
 * silently discarded every indirect call into the top two thirds of the game,
 * including the one that enters its main. No log, no crash: eax = 0 and carry
 * on, which looks exactly like a function that returned early.
 *
 * Zero until the layout is initialised, which the macro treats as "allow" so
 * nothing breaks before the title is loaded. */
uint32_t g_xbox_image_lo = 0;
uint32_t g_xbox_image_hi = 0;
uint32_t g_xbox_code_lo = 0;
uint32_t g_xbox_code_hi = 0;

/* Global registers for recompiled code (via recomp_types.h) */
/* Each guest thread's TIB. The first thread uses the one the loader built;
 * a spawned thread gets its own from xbox_AllocThreadTib(). */
#if defined(RECOMP_REGS_BLOCK)
/* Every guest register, in one variable (recomp_regs.h): the same starting
 * values as the variables they are elsewhere, each explained where it is. */
__thread struct RecompRegs g_recomp_regs __attribute__((aligned(64))) = {
    .r_fs_base = XBOX_TIB_MAIN,
    .r_fp_control_word = 0x037Fu,
    .r_mxcsr = 0x1F80u,
    .r_fp_cc = 0x4000,
    .r_eflags = 0x00000202u,
};
#else
RECOMP_TLS uint32_t g_fs_base = XBOX_TIB_MAIN;
#endif

/* The shape of the TLS block the loader built, so a new thread can be
 * given one just like it: where the initialised image data starts, how
 * big the block is, and how big the per-thread structure slot 0 points
 * at is. Zero total means the image had no TLS directory. */
static uint32_t g_tls_template_va, g_tls_total, g_tls_thread_size = 64;

#if !defined(RECOMP_REGS_BLOCK)
RECOMP_TLS uint32_t g_eax = 0, g_ecx = 0, g_edx = 0, g_esp = 0;
RECOMP_TLS uint32_t g_ebx = 0, g_esi = 0, g_edi = 0;
#endif

#ifdef RECOMP_ABI_CHECK
/* Report a lifted function that returned without restoring ebx/esi/edi.
 *
 * Those are callee-saved on x86, and the recompiler keeps them in globals, so
 * a function whose epilogue was never lifted corrupts its caller rather than
 * itself -- an error with no crash and no message, just less work silently
 * done. Ranked by hit count so the routine breaking a hot loop stands out from
 * the one-offs; -DRECOMP_ABI_CHECK only, since it costs three compares on
 * every indirect call.
 */
extern volatile uint32_t g_icall_trace[16];
extern volatile uint32_t g_icall_trace_idx;

/*
 * Both switches, and the repair.
 *
 * RECOMP_ABI_CHECK=1 turns the comparison on. RECOMP_ABI_RESTORE=1 also puts
 * the three registers back, which is less papering over the bug than
 * asserting what the architecture already promises: ebx, esi and edi are
 * callee-saved under every convention this title uses, so a caller is
 * entitled to find them unchanged, and a lifted callee that loses one has
 * broken a contract rather than done something unusual. Restoring them turns
 * a pointer that goes wrong several frames later into nothing at all -- and
 * that is exactly the shape of the crash that kills a run in twenty: a table
 * walk keeps its cursor in esi, calls a virtual on each entry, and one of
 * those calls comes back with esi holding something else.
 *
 * A repair and not a cure: esp is deliberately left alone, because whether
 * the callee or the caller pops the arguments is a property of the
 * convention and there is no single right answer at the call site. A callee
 * that returns with esp wrong has damaged its caller's stack, and the summary
 * below is what names it so the lifter can be fixed properly.
 */
int g_recomp_abi_check;
int g_recomp_abi_restore;
uint64_t g_recomp_abi_repairs;      /* counted by the macro, not here */
static uint64_t g_abi_events;

enum { ABI_SLOTS = 32 };
static uint32_t g_abi_seen[ABI_SLOTS];
static uint64_t g_abi_hits[ABI_SLOTS];
static int      g_abi_count;

/* Printed from atexit and also every so often as the run goes.
 *
 * atexit alone is no use here: a run under test is killed rather than exited,
 * and a killed process runs no atexit handlers, so the one line that says
 * what the repair actually did was never seen. The periodic copy costs a
 * comparison on a path that is already rare. */
static void recomp_abi_summary(void)
{
    int i, j;
    uint64_t save[ABI_SLOTS];
    if (!g_abi_count)
        return;
    for (i = 0; i < g_abi_count; i++)
        save[i] = g_abi_hits[i];
    fprintf(stderr, "[ABI] %llu calls came back with a callee-saved register "
                    "changed; %llu repaired. By callee:\n",
            (unsigned long long)g_abi_events,
            (unsigned long long)g_recomp_abi_repairs);
    /* Ranked: one routine in a hot loop and twenty one-off oddities are the
     * same list unsorted, and only the first is worth a morning. */
    for (j = 0; j < g_abi_count && j < 12; j++) {
        int best = -1;
        for (i = 0; i < g_abi_count; i++)
            if (g_abi_hits[i] && (best < 0 || g_abi_hits[i] > g_abi_hits[best]))
                best = i;
        if (best < 0) break;
        fprintf(stderr, "        sub_%08X  %llu time(s)\n",
                g_abi_seen[best], (unsigned long long)g_abi_hits[best]);
        g_abi_hits[best] = 0;
    }
    for (i = 0; i < g_abi_count; i++)
        g_abi_hits[i] = save[i];
    fflush(stderr);
}

__attribute__((constructor))
static void recomp_abi_switches(void)
{
    if (getenv("RECOMP_ABI_RESTORE")) {
        g_recomp_abi_restore = 1;
        g_recomp_abi_check = 1;
    }
    if (getenv("RECOMP_ABI_CHECK"))
        g_recomp_abi_check = 1;
    if (g_recomp_abi_check)
        atexit(recomp_abi_summary);
}

void recomp_abi_violation_log(uint32_t va, uint32_t ebx0, uint32_t esi0,
                              uint32_t edi0, uint32_t esp0)
{
    enum { SLOTS = ABI_SLOTS };
    uint32_t *seen = g_abi_seen;
    uint64_t *hits = g_abi_hits;
    int count = g_abi_count;
    int i;

    g_abi_events++;

    for (i = 0; i < count; i++)
        if (seen[i] == va)
            break;
    if (i == count) {
        if (count == SLOTS)
            return;
        seen[count] = va;
        hits[count] = 0;
        g_abi_count = ++count;
        fprintf(stderr, "[ABI] sub_%08X:%s%s%s%s\n"
                        "      ebx %08X->%08X esi %08X->%08X"
                        " edi %08X->%08X esp %08X->%08X\n",
                va,
                g_ebx != ebx0 ? " ebx" : "",
                g_esi != esi0 ? " esi" : "",
                g_edi != edi0 ? " edi" : "",
                g_esp < esp0 + 4 ? " esp(epilogue never ran)" : "",
                ebx0, g_ebx, esi0, g_esi, edi0, g_edi, esp0, g_esp);
        /* esp coming back too HIGH means some callee popped arguments that
         * were never pushed -- a convention mismatch the one-sided invariant
         * above cannot see. The most recent indirect targets are the usual
         * suspects, so name them. */
        {
            int t;
            fprintf(stderr, "      esp delta %+d, recent icall targets:",
                    (int)(g_esp - esp0));
            for (t = 4; t >= 1; t--)
                fprintf(stderr, " %08X",
                        g_icall_trace[(g_icall_trace_idx - t) & 15]);
            fputc('\n', stderr);
        }
        fflush(stderr);
    }
    hits[i]++;
    /* Every so often, not only at exit: see the note on recomp_abi_summary. */
    if ((g_abi_events % 256) == 0)
        recomp_abi_summary();
}
#endif

/* SEH frame pointer bridge (see recomp_types.h for explanation) */
#if !defined(RECOMP_REGS_BLOCK)
RECOMP_TLS uint32_t g_seh_ebp = 0;
RECOMP_TLS double g_fp_stack[8];
RECOMP_TLS int g_fp_top = 0;
/* x87 control and status. The reset default masks every exception and
 * rounds to nearest, which is what the CRT expects before _control87. */
RECOMP_TLS uint16_t g_fp_control_word = 0x037Fu;
RECOMP_TLS uint32_t g_mxcsr = 0x1F80u;
RECOMP_TLS int g_fp_cmp = 0;
RECOMP_TLS uint16_t g_fp_cc = 0x4000;

/* Defined below, with the other guest registers. */
extern RECOMP_TLS uint32_t g_ebp;
extern RECOMP_TLS uint32_t g_eax, g_ecx, g_edx, g_ebx, g_esi, g_edi;
#endif

/* ---- non-local jumps ---------------------------------------------------
 *
 * The native half of the guest's setjmp/longjmp. See recomp_types.h for why a
 * guest-only longjmp is not enough; in short, the recompiled frames are C
 * frames and something has to unwind them.
 *
 * Keyed by guest buffer address, per thread. Buffers nest, so jumping to an
 * outer one discards every inner entry -- those frames are gone.
 */
#define RECOMP_JMPBUF_SLOTS 32

typedef struct {
    uint32_t buf_va;
    jmp_buf  native;
} recomp_jmp_slot;

static RECOMP_TLS recomp_jmp_slot s_jmp[RECOMP_JMPBUF_SLOTS];
static RECOMP_TLS int             s_jmp_used;

jmp_buf *recomp_setjmp_slot(uint32_t buf_va)
{
    int i;

    for (i = 0; i < s_jmp_used; i++)
        if (s_jmp[i].buf_va == buf_va)
            return &s_jmp[i].native;      /* the same buffer, re-armed */
    if (s_jmp_used >= RECOMP_JMPBUF_SLOTS)
        s_jmp_used = RECOMP_JMPBUF_SLOTS - 1;   /* keep the deepest */
    s_jmp[s_jmp_used].buf_va = buf_va;
    return &s_jmp[s_jmp_used++].native;
}

int recomp_guest_longjmp(uint32_t buf_va, uint32_t value)
{
    const uint8_t *mem = (const uint8_t *)g_memory_offset;
    int i;

    for (i = s_jmp_used - 1; i >= 0; i--) {
        if (s_jmp[i].buf_va != buf_va)
            continue;

        /* The callee-saved registers and the stack, exactly as the CRT's
         * longjmp restores them: esp is the setjmp-time esp plus the return
         * address that setjmp's own ret would have popped. */
        g_ebx = *(const uint32_t *)(mem + buf_va + 0x04);
        g_edi = *(const uint32_t *)(mem + buf_va + 0x08);
        g_esi = *(const uint32_t *)(mem + buf_va + 0x0C);
        g_esp = *(const uint32_t *)(mem + buf_va + 0x10) + 4;

        /* ebp is a C local in every translated function, and a local modified
         * after setjmp is indeterminate once longjmp lands. Hand the resumed
         * frame its saved value back through the globals it already reads. */
        g_seh_ebp = *(const uint32_t *)(mem + buf_va + 0x00);
        g_ebp     = g_seh_ebp;

        s_jmp_used = i + 1;   /* the inner buffers died with their frames */
        longjmp(s_jmp[i].native, value ? (int)value : 1);
    }
    return 0;
}

/* Watchdog: dump the guest call stack if the title stops making progress.
 *
 * A hang gives nothing to work from -- no crash, no last log line, no native
 * stack that means anything, because the guest frames live in guest memory and
 * the native one only shows whichever translated function is spinning. Sampling
 * the guest stack from a second thread is the one view that says where the
 * title actually is. Same GS format the crash handler uses, so tools/
 * stackwalk.py reads either.
 *
 * Off unless RECOMP_WATCHDOG_SECS is set, so it costs a getenv in normal runs.
 */
/* Defined below, after the watchdog. */
extern volatile uint32_t g_icall_trace[16];
extern volatile uint32_t g_icall_trace_idx;
extern volatile uint64_t g_icall_count;

static uint32_t *s_watchdog_esp;
/* The other guest registers are thread-local too, so the watchdog has to be
 * handed the guest thread's copies rather than reading its own -- which are
 * always zero, and read as "every register is null" at exactly the moment the
 * registers are the thing being asked about. */
static uint32_t *s_watchdog_regs[6];
static unsigned  s_watchdog_secs;

static DWORD WINAPI xbox_watchdog_thread(LPVOID unused)
{
    const uint8_t *mem;
    uint32_t esp, i;

    (void)unused;
    Sleep(s_watchdog_secs * 1000u);

    mem = (const uint8_t *)g_memory_offset;
    esp = s_watchdog_esp ? *s_watchdog_esp : 0;
    fprintf(stderr, "[WATCHDOG] no exit after %us; guest esp=0x%08X\n"
            "  regs: eax=%08X ecx=%08X edx=%08X ebx=%08X esi=%08X edi=%08X\n",
            s_watchdog_secs, esp,
            s_watchdog_regs[0] ? *s_watchdog_regs[0] : 0,
            s_watchdog_regs[1] ? *s_watchdog_regs[1] : 0,
            s_watchdog_regs[2] ? *s_watchdog_regs[2] : 0,
            s_watchdog_regs[3] ? *s_watchdog_regs[3] : 0,
            s_watchdog_regs[4] ? *s_watchdog_regs[4] : 0,
            s_watchdog_regs[5] ? *s_watchdog_regs[5] : 0);
    /* The recent indirect-call targets name whatever is spinning: a stuck loop
     * inside a function reached through a pointer leaves no clue on the stack
     * beyond the return address of the call that entered it. */
    {
        uint32_t k;
        /* The running indirect-call total separates a hang from mere
         * slowness. Kernel calls cannot: a pure CPU loop makes none, so
         * "same count at 20s and 60s" proves nothing about it. */
        fprintf(stderr, "  icalls so far: %llu\n",
                (unsigned long long)g_icall_count);
        fprintf(stderr, "  recent ICALL targets:");
        for (k = 0; k < 16; k++)
            fprintf(stderr, " %08X",
                    g_icall_trace[(g_icall_trace_idx + k) & 15]);
        fprintf(stderr, "\n");
    }
    /* Guest globals worth seeing at the moment of the hang.
     *
     * RECOMP_PEEK is otherwise only sampled by the pushbuffer reporter, which
     * a title that hangs before rendering never reaches -- and a spin that
     * makes no kernel calls is invisible to RECOMP_KERNEL_WATCH too. A pure
     * CPU loop polling a global is exactly the case neither of those covers.
     */
    {
        const char *spec = getenv("RECOMP_PEEK");
        char buf[256], *q, *end;
        if (spec && *spec) {
            strncpy(buf, spec, sizeof buf - 1);
            buf[sizeof buf - 1] = 0;
            fprintf(stderr, "  peek:");
            for (q = buf; *q; ) {
                unsigned long va = strtoul(q, &end, 0);
                if (end == q)
                    break;
                if (va >= XBOX_BASE_ADDRESS && va < XBOX_TOTAL_RAM)
                    fprintf(stderr, " [%08lX]=%08X", va,
                            *(const uint32_t *)(mem + va));
                q = (*end == ',') ? end + 1 : end;
            }
            fprintf(stderr, "\n");
        }
    }

    for (i = 0; i < 400 && esp; i++) {
        uint32_t a = esp + i * 4;
        if (a < XBOX_STACK_BASE || a >= XBOX_STACK_TOP) break;
        fprintf(stderr, "    GS %08X %08X\n", a,
                *(const uint32_t *)(mem + a));
    }
    fflush(stderr);
    _exit(3);
    return 0;
}

void xbox_WatchdogStart(void)
{
    const char *secs = getenv("RECOMP_WATCHDOG_SECS");
    HANDLE h;

    if (!secs || !*secs)
        return;
    s_watchdog_secs = (unsigned)atoi(secs);
    if (!s_watchdog_secs)
        return;

    /* Taken on the guest thread: g_esp is thread-local, so the watchdog has to
     * be handed the address of the one that matters rather than reading its
     * own, which is always zero. */
    s_watchdog_esp = &g_esp;
    s_watchdog_regs[0] = &g_eax; s_watchdog_regs[1] = &g_ecx;
    s_watchdog_regs[2] = &g_edx; s_watchdog_regs[3] = &g_ebx;
    s_watchdog_regs[4] = &g_esi; s_watchdog_regs[5] = &g_edi;
    h = CreateThread(NULL, 0, xbox_watchdog_thread, NULL, 0, NULL);
    if (h)
        CloseHandle(h);
}

/* SSE. 128 bits of architectural state, per-thread like the rest. */
#if !defined(RECOMP_REGS_BLOCK)
RECOMP_TLS RecompMmx g_mm0, g_mm1, g_mm2, g_mm3;
RECOMP_TLS RecompMmx g_mm4, g_mm5, g_mm6, g_mm7;
RECOMP_TLS RecompXmm g_xmm0, g_xmm1, g_xmm2, g_xmm3;
RECOMP_TLS RecompXmm g_xmm4, g_xmm5, g_xmm6, g_xmm7;
/* Last frame established by `mov ebp, esp`. Read by frameless functions
 * that address their caller's frame through ebp. */
RECOMP_TLS uint32_t g_ebp = 0;

/* EFLAGS.DF. Zero means the string instructions walk forwards, which is the
 * ABI's resting state and what almost every one of them does -- so this is
 * almost always 0 and costs a predictable branch. The exceptions are the ones
 * that matter: MSVC's strrchr/wcsrchr scan backwards from the terminator with
 * `std; repne scasb`, and memmove goes backwards when its regions overlap the
 * wrong way. Thread-local, because `std` and the `cld` that undoes it can land
 * in different lifted bodies of the same guest routine. */
RECOMP_TLS int g_df = 0;
/* EFLAGS: the image pushfd and popfd use (see recomp_types.h). Bit 1 is
 * always set and IF is on, as in any guest thread the kernel schedules. */
RECOMP_TLS uint32_t g_eflags = 0x00000202u;
#endif

/* ICALL trace ring buffer */
volatile uint32_t g_icall_trace[16] = {0};
volatile uint32_t g_icall_trace_idx = 0;
volatile uint64_t g_icall_count = 0;

/* Used only by the startup RAM probe below: a store that faults means the
 * backing object is shorter than the mapping claims, and the probe wants to
 * carry on past it rather than die. */
#if !defined(_WIN32)
static volatile sig_atomic_t g_ram_probe_failed;
static sigjmp_buf g_ram_probe_jmp;

static void ram_probe_handler(int s)
{
    (void)s;
    g_ram_probe_failed = 1;
    siglongjmp(g_ram_probe_jmp, 1);
}
#endif


BOOL xbox_MemoryLayoutInit(const void *xbe_data, size_t xbe_size)
{
    DWORD old_protect;
    const uint8_t *xbe = (const uint8_t *)xbe_data;

    if (g_memory_base) {
        fprintf(stderr, "xbox_MemoryLayoutInit: already initialized\n");
        return FALSE;
    }

    /*
     * Calculate the full range we need to map.
     * From XBOX_MAP_START (0x0) to the end of the furthest section.
     * This includes low memory (KPCR at 0x0-0xFF) which game code reads
     * from, the XBE sections, and the simulated stack.
     */
    /* Map the full Xbox address space (covers all sections + stack + heap).
     * Size is runtime-configurable: retail 64 MB, devkit debug builds 128 MB. */
    /* The mapped range, which is not necessarily RAM. Mirrors are placed
     * at multiples of this, so growing it is what stops a title's
     * above-RAM allocations from aliasing low memory. */
    g_memory_size = g_xbox_map_size ? g_xbox_map_size : g_xbox_total_ram;

    /*
     * Create a file mapping backed by the page file.
     *
     * Using file mapping instead of VirtualAlloc allows us to map the same
     * physical pages at multiple virtual addresses via MapViewOfFileEx.
     * This is critical for the Xbox RAM mirror: the Xbox memory controller
     * uses a 26-bit address bus, so ALL addresses wrap modulo 64 MB.
     * Code that writes to address 0x20000448 is really writing to 0x00000448.
     * With file mapping views, we create aliased mappings at 64 MB intervals
     * that all point to the same physical memory.
     */
    g_mapping_handle = CreateFileMappingA(
        INVALID_HANDLE_VALUE,   /* page file backed */
        NULL,                   /* default security */
        PAGE_READWRITE,         /* read-write access */
        0,                      /* high DWORD of size */
        (DWORD)g_memory_size,   /* low DWORD of size (64 MB) */
        NULL                    /* unnamed mapping */
    );
    if (!g_mapping_handle) {
        fprintf(stderr, "xbox_MemoryLayoutInit: CreateFileMapping failed (error %lu)\n",
                GetLastError());
        return FALSE;
    }

    /*
     * Map the base view at the desired virtual address.
     * Try the original Xbox base address first. If that fails (common on
     * Windows 11 where low addresses are often reserved), try page-aligned
     * addresses upward until we find a free region.
     */
    {
        static const uintptr_t try_bases[] = {
            XBOX_BASE_ADDRESS,      /* 0x00010000 - original Xbox address */
            0x00800000,             /* 8 MB - above typical PEB/TEB region */
            0x01000000,             /* 16 MB */
            0x02000000,             /* 32 MB */
            0x10000000,             /* 256 MB */
            0,                      /* sentinel - let OS choose */
        };

        /* The sentinel is a candidate, not a terminator: "let the OS choose"
         * is the case that matters on a host where every fixed address is
         * refused -- macOS reserves the whole low 4 GB of a 64-bit process,
         * so all five hints fail there and the run has nothing but this.
         * Nothing downstream needs a particular address; the layout is
         * expressed as an offset from whatever we get. */
        /*
         * First, try to own the whole guest span outright.
         *
         * On macOS an address hint to mmap is not a hint, it is ignored: a
         * probe asking for four different addresses got the same
         * kernel-chosen one back every time. So the candidate walk below can
         * never place anything where it wants there, and the tiled aperture
         * at 0xF0000000 -- the window titles render through -- was refused on
         * every run, which is not something the emulation can work around.
         *
         * Reserving four gigabytes and letting the kernel say where turns
         * that around: inside a span this process owns, MAP_FIXED is not a
         * gamble but a placement, and every mirror and aperture lands at its
         * exact offset from the base. Nothing downstream wants a particular
         * address -- the whole layout is expressed as an offset -- so where
         * the kernel puts it does not matter.
         */
#if !defined(_WIN32)
        {
            void *span = win32_reserve_address_space(NULL, (size_t)0x100000000ULL);
            if (span) {
                g_memory_base = MapViewOfFileEx(g_mapping_handle,
                                                FILE_MAP_ALL_ACCESS, 0, 0,
                                                g_memory_size, span);
                if (g_memory_base)
                    fprintf(stderr, "  Guest address space: 4096 MB reserved"
                                    " at %p\n", span);
            }
        }
#endif

        for (int i = 0; !g_memory_base
                     && i < (int)(sizeof try_bases / sizeof try_bases[0]); i++) {
            LPVOID hint = try_bases[i] ? (LPVOID)try_bases[i] : NULL;
            g_memory_base = MapViewOfFileEx(
                g_mapping_handle,
                FILE_MAP_ALL_ACCESS,
                0, 0,           /* offset into mapping */
                g_memory_size,  /* size */
                hint            /* desired base address */
            );
            if (g_memory_base) {
                if (try_bases[i] != 0 && (uintptr_t)g_memory_base != try_bases[i]) {
                    /* OS gave us a different address, retry */
                    UnmapViewOfFile(g_memory_base);
                    g_memory_base = NULL;
                    continue;
                }
                break;
            }
        }
    }

    if (!g_memory_base) {
        fprintf(stderr, "xbox_MemoryLayoutInit: failed to map base view (%zu KB)\n",
                g_memory_size / 1024);
        CloseHandle(g_mapping_handle);
        g_mapping_handle = NULL;
        return FALSE;
    }

    g_memory_offset = (uintptr_t)g_memory_base - XBOX_MAP_START;

    /*
     * Prove the RAM view is writable end to end.
     *
     * A native arm64 run kept dying with SIGBUS on an ordinary byte store
     * about twenty-two megabytes into guest RAM -- and a byte store cannot be
     * misaligned, so the fault code was not saying what it appeared to say.
     * The two remaining explanations are a protection this process applied by
     * accident and a mapping that is shorter than it claims, and one write per
     * megabyte tells them apart in a few microseconds. Everything downstream
     * assumes this window is sixty-four megabytes of writable memory; if it is
     * not, saying so here is worth far more than the crash it becomes later.
     */
#if !defined(_WIN32)
    {
        struct sigaction sa, old_bus, old_segv;
        volatile size_t off;

        memset(&sa, 0, sizeof sa);
        sa.sa_handler = ram_probe_handler;
        sigemptyset(&sa.sa_mask);
        sigaction(SIGBUS, &sa, &old_bus);
        sigaction(SIGSEGV, &sa, &old_segv);

        for (off = 0; off < g_memory_size; off += 1024 * 1024) {
            volatile unsigned char *p = (volatile unsigned char *)g_memory_base + off;
            g_ram_probe_failed = 0;
            if (sigsetjmp(g_ram_probe_jmp, 1) == 0) {
                unsigned char saved = *p;
                *p = 0xA5;
                if (*p != 0xA5) g_ram_probe_failed = 1;
                *p = saved;
            }
            if (g_ram_probe_failed) {
                fprintf(stderr, "  WARNING: guest RAM is not writable from"
                                " 0x%08X on (%zu of %zu MB usable) -- the"
                                " backing object is short\n",
                        (unsigned)(XBOX_MAP_START + off),
                        off / (1024 * 1024), g_memory_size / (1024 * 1024));
                break;
            }
        }
        sigaction(SIGBUS, &old_bus, NULL);
        sigaction(SIGSEGV, &old_segv, NULL);
        if (!g_ram_probe_failed)
            fprintf(stderr, "  Guest RAM: %zu MB writable end to end\n",
                    g_memory_size / (1024 * 1024));
    }
#endif

    /* Claim the rest of the guest's four gigabytes before anything else can.
     *
     * Everything above the base view sits at an exact offset from it: the RAM
     * mirrors, the tiled aperture at 0xF0000000 that titles render through,
     * and the device windows. Each of those was asking the kernel for its
     * address and accepting a refusal, which on macOS is what the tiled
     * aperture got every single run -- and a render target write to an
     * unmapped page faults, so the console's normal way of drawing a frame
     * did not work at all there.
     *
     * Reserving the span as unreadable pages turns those from requests into
     * placements: the mappings that follow replace our own reservation rather
     * than competing for territory. Unreadable rather than absent is also
     * worth having on its own -- a guest pointer that strays into a hole now
     * faults where it happened instead of landing on an unrelated host
     * allocation.
     *
     * Best effort: on a host that will not give up the span, the individual
     * mappings fall back to asking, exactly as before.
     */
#if !defined(_WIN32)
    /* If the span above was taken, every window below is already inside
     * territory this process owns and will be placed rather than requested.
     * If it was not -- a host too fragmented for four contiguous gigabytes --
     * the mirrors and apertures fall back to asking, exactly as before. */
#endif

    /* Guest page zero: no access.
     *
     * Nothing legitimate lives there -- every XBE's image base is 0x00010000
     * and the TIB now sits at XBOX_FS_BASE -- so any access is a null pointer
     * the title dereferenced. Left readable it did quiet damage: a null check
     * of the form `cmp byte [ecx], 0` read whatever happened to be at 0 and
     * decided the pointer was fine, and a store through a null pointer landed
     * on real memory and surfaced as corruption somewhere unrelated. Faulting
     * here turns both into one access violation at the instruction that made
     * the mistake, which the crash handler can name.
     *
     * Opt-in through RECOMP_TRAP_NULL, because it converts a class of bug the
     * title currently survives into a hard stop: a guest that dereferences null
     * and ignores the result keeps running while page zero reads as zero, and
     * stops dead once it faults. That is the right default for hunting one of
     * these and the wrong one for making progress past the rest, so it is a
     * switch rather than a policy.
     *
     * Note this is separate from moving the TIB off page zero, which is not
     * optional: with the TIB gone, address 0 reads as plain zero, so a null
     * check written as a load through the pointer now gets the answer it
     * expects whether or not the page is trapped.
     *
     * Best-effort: failing to protect it costs only the diagnostic. */
    if (XBOX_MAP_START == 0 && getenv("RECOMP_TRAP_NULL")) {
        DWORD old_protect;
        if (VirtualProtect(g_memory_base, 0x1000, PAGE_NOACCESS, &old_protect))
            fprintf(stderr, "  guest page 0 is PAGE_NOACCESS"
                            " (null dereferences fault)\n");
    }

    if (g_memory_offset == 0) {
        fprintf(stderr, "xbox_MemoryLayoutInit: mapped %zu KB at 0x%08X (original Xbox address)\n",
                g_memory_size / 1024, XBOX_MAP_START);
    } else {
        fprintf(stderr, "xbox_MemoryLayoutInit: mapped %zu KB at 0x%p (offset %+td from Xbox base)\n",
                g_memory_size / 1024, g_memory_base, g_memory_offset);
    }

    /*
     * Helper macro: convert Xbox VA to actual mapped address.
     * When g_memory_offset == 0 (ideal case), this is identity.
     */
    #define XBOX_VA(va) ((void *)((uintptr_t)(va) + g_memory_offset))

    /*
     * Copy XBE header to base address.
     * The Xbox kernel maps the XBE image header at 0x00010000.
     * Game code reads kernel thunk table, certificate data, and
     * section info from this region.
     */
    {
        /* XBE header size is at file offset 0x0108 (SizeOfImageHeader) */
        DWORD header_size = 0;
        if (xbe_size >= 0x10C) {
            header_size = *(const DWORD *)(xbe + 0x0108);
        }
        if (header_size == 0 || header_size > 0x10000)
            header_size = 0x1000;  /* fallback: 4KB */
        if (header_size > xbe_size)
            header_size = (DWORD)xbe_size;
        memcpy(XBOX_VA(XBOX_BASE_ADDRESS), xbe, header_size);
        fprintf(stderr, "  XBE header: %u bytes at %p (Xbox VA 0x%08X)\n",
                header_size, XBOX_VA(XBOX_BASE_ADDRESS), XBOX_BASE_ADDRESS);
    }

    /*
     * Dynamically load ALL XBE sections by parsing the section headers.
     *
     * This replaces the old approach of hardcoding section addresses for
     * a specific game (Burnout 3). By reading the section table from the
     * XBE header, any game's sections are loaded automatically.
     *
     * Every section is copied to its original Xbox VA:
     * - .text: needed because memory walkers may scan code pages
     * - .rdata: constants, vtables, kernel thunk table
     * - .data: global variables (initialized portion from XBE, BSS zeroed)
     * - XDK library sections (D3D, DSOUND, WMADEC, XPP, etc.)
     * - DOLBY, BINK, XTIMAGE, etc.
     */
    {
        DWORD base_addr = *(const DWORD *)(xbe + XBE_BASE_ADDR_OFFSET);
        DWORD num_sections = *(const DWORD *)(xbe + XBE_SECTION_COUNT_OFFSET);
        DWORD sect_headers_va = *(const DWORD *)(xbe + XBE_SECTION_HEADERS_OFFSET);
        DWORD sect_headers_off = sect_headers_va - base_addr;
        int sections_loaded = 0;
        size_t total_bytes = 0;

        if (num_sections > 64) num_sections = 64;  /* sanity cap */

        fprintf(stderr, "  XBE sections: %u (headers at file offset 0x%08X)\n",
                num_sections, sect_headers_off);

        for (DWORD si = 0; si < num_sections; si++) {
            if (sect_headers_off + (si + 1) * SECTHDR_SIZE > xbe_size) break;

            const uint8_t *sh = xbe + sect_headers_off + si * SECTHDR_SIZE;
            DWORD sec_va       = *(const DWORD *)(sh + SECTHDR_VA);
            DWORD sec_vsize    = *(const DWORD *)(sh + SECTHDR_VSIZE);
            DWORD sec_raw_off  = *(const DWORD *)(sh + SECTHDR_RAW_OFFSET);
            DWORD sec_raw_size = *(const DWORD *)(sh + SECTHDR_RAW_SIZE);
            DWORD sec_name_va  = *(const DWORD *)(sh + SECTHDR_NAME_ADDR);

            /* Read section name from XBE header */
            const char *sec_name = "?";
            DWORD name_off = sec_name_va - base_addr;
            if (name_off < xbe_size && name_off + 8 <= xbe_size)
                sec_name = (const char *)(xbe + name_off);

            /* Validate: section must fit within our 64MB mapped region */
            if (sec_va < XBOX_BASE_ADDRESS || sec_va + sec_vsize > XBOX_TOTAL_RAM)
                continue;

            /* Determine copy size (raw_size may exceed vsize due to alignment) */
            DWORD copy_size = (sec_raw_size < sec_vsize) ? sec_raw_size : sec_vsize;

            /* Zero the full virtual size first (handles BSS) */
            memset(XBOX_VA(sec_va), 0, sec_vsize);

            /* Copy initialized data from XBE */
            if (copy_size > 0 && sec_raw_off + copy_size <= xbe_size) {
                memcpy(XBOX_VA(sec_va), xbe + sec_raw_off, copy_size);
            }

            /* Every loaded section, executable or not. Anything that writes
             * guest memory from outside the title -- the pushbuffer executor
             * clearing a surface, say -- needs to know where the title itself
             * lives, because scribbling on it is not a rendering artefact, it
             * is the title's code and globals gone. */
            if (!g_xbox_image_lo || sec_va < g_xbox_image_lo)
                g_xbox_image_lo = sec_va;
            if (sec_va + sec_vsize > g_xbox_image_hi)
                g_xbox_image_hi = sec_va + sec_vsize;

            /* Executable sections define the range indirect calls may target.
             * XBE section flag 0x04 is EXECUTABLE. */
            if (*(const DWORD *)(sh + SECTHDR_FLAGS) & 0x00000004u) {
                if (!g_xbox_code_lo || sec_va < g_xbox_code_lo)
                    g_xbox_code_lo = sec_va;
                if (sec_va + sec_vsize > g_xbox_code_hi)
                    g_xbox_code_hi = sec_va + sec_vsize;
            }

            sections_loaded++;
            total_bytes += copy_size;

            fprintf(stderr, "  [%2u] %-12s VA=0x%08X vsize=%-8u raw=0x%08X rsize=%-8u%s\n",
                    si, sec_name, sec_va, sec_vsize, sec_raw_off, sec_raw_size,
                    (sec_raw_size < sec_vsize) ? " (BSS)" : "");
        }

        fprintf(stderr, "  Loaded %d/%u sections (%zu bytes total)\n",
                sections_loaded, num_sections, total_bytes);
    }

    /*
     * Parse the kernel thunk table address from the XBE header.
     * The XBE stores KernelImageThunkAddress at offset 0x0158, XOR-encrypted.
     * The key differs between retail and debug XBEs, and there is no flag
     * saying which was used -- decode with both and keep whichever lands in
     * the mapped address range (this is what tools/xbe_parser does).
     *
     * Debug XBEs are not an edge case here: they are the builds most worth
     * recompiling, since they still carry assert strings and symbols. Halo's
     * cachebeta.xbe is one, and assuming the retail key decoded its thunk
     * table to 0xB4F98174 instead of 0x00253090, which silently fell back to
     * the compile-time default and resolved 0 of 378 kernel imports.
     */
    if (xbe_size >= 0x015C) {
        uint32_t thunk_raw = *(const uint32_t *)(xbe + 0x0158);
        uint32_t thunk_retail = thunk_raw ^ 0x5B6D40B6;  /* retail XOR key */
        uint32_t thunk_debug  = thunk_raw ^ 0xEFB1F152;  /* debug XOR key  */
        uint32_t thunk_va;

        if (thunk_retail >= XBOX_BASE_ADDRESS && thunk_retail < XBOX_TOTAL_RAM) {
            thunk_va = thunk_retail;
        } else {
            thunk_va = thunk_debug;
        }

        /* Validate: thunk VA should be within our mapped region */
        if (thunk_va >= XBOX_BASE_ADDRESS && thunk_va < XBOX_TOTAL_RAM) {
            /* Count thunk entries by scanning until we hit 0 */
            uint32_t thunk_count = 0;
            /* XBOX_KERNEL_THUNK_TABLE_SIZE, not 366: the kernel exports 378
             * slots, and kernel.h notes 366 is short by 12. A title importing
             * a high ordinal would have had its table truncated here. */
            for (uint32_t t = 0; t < XBOX_KERNEL_THUNK_TABLE_SIZE; t++) {
                uint32_t entry = *(volatile uint32_t *)((uintptr_t)(thunk_va + t * 4) + g_memory_offset);
                if (entry == 0) break;
                thunk_count++;
            }
            xbox_kernel_set_thunk_address(thunk_va, thunk_count);
            fprintf(stderr, "  Kernel thunks: %u entries at Xbox VA 0x%08X\n",
                    thunk_count, thunk_va);
        } else {
            fprintf(stderr, "  WARNING: kernel thunk VA 0x%08X out of range (raw=0x%08X)\n",
                    thunk_va, thunk_raw);
        }
    }

    /*
     * NOTE: .rdata is NOT set read-only.
     * VirtualProtect rounds to page boundaries, and the .rdata end (0x003B2454)
     * and .data start (0x003B2360) share the same 4KB page (0x003B2000-0x003B2FFF).
     * Making .rdata read-only also makes the first ~0xCA0 bytes of .data read-only,
     * which causes game initialization code to fault when writing to .data globals
     * in that overlap range.
     */
    (void)old_protect;

    #undef XBOX_VA

    /* Set the global offset for recompiled code MEM macros */
    g_xbox_mem_offset = g_memory_offset;

    /*
     * Initialize the Xbox stack for recompiled code.
     * The stack area lives at XBOX_STACK_BASE in Xbox address space.
     * g_esp is the global stack pointer shared by all translated functions.
     */
    g_esp = XBOX_STACK_TOP;
    fprintf(stderr, "  Stack: %u KB at Xbox VA 0x%08X (ESP = 0x%08X)\n",
            XBOX_STACK_SIZE / 1024, XBOX_STACK_BASE, g_esp);

    /*
     * Populate the fake Thread Information Block (TIB) at Xbox VA 0x0.
     *
     * The original Xbox code uses fs:[offset] to read per-thread data,
     * but the recompiler drops the fs: segment prefix and generates
     * MEM32(offset) instead. Since we mapped low memory (0x0-0xFFFF),
     * we populate the TIB fields that game code accesses:
     *
     *   fs:[0x00] = SEH exception list (-1 = end of chain)
     *   fs:[0x04] = stack base (top of stack)
     *   fs:[0x08] = stack limit (bottom of stack)
     *   fs:[0x18] = self pointer (TIB address)
     *   fs:[0x20] = KPCR Prcb pointer (→ fake structure)
     *   fs:[0x28] = TLS / RW engine context pointer
     *
     * We use free space in the BSS area for the fake structures.
     */
    {
        #define XBOX_VA(va) ((void *)((uintptr_t)(va) + g_memory_offset))
        #define MEM32_INIT(va, val) (*(uint32_t *)XBOX_VA(va) = (uint32_t)(val))

        /* Fake TIB at address 0x0 */
        MEM32_INIT(XBOX_FS_BASE + 0x00, 0xFFFFFFFF);       /* SEH: end of chain */
        MEM32_INIT(XBOX_FS_BASE + 0x04, XBOX_STACK_TOP);   /* Stack base (high address) */
        MEM32_INIT(XBOX_FS_BASE + 0x08, XBOX_STACK_BASE);  /* Stack limit (low address) */
        MEM32_INIT(XBOX_FS_BASE + 0x18, XBOX_FS_BASE);     /* Self pointer */

        /*
         * fs:[0x20] - On Xbox KPCR, this is the Prcb pointer.
         * Game code reads [fs:[0x20] + 0x250] which on the real Xbox
         * accesses a D3D cache structure. We set it to 0 so the read
         * at offset 0x250 returns 0, causing the cache init to be skipped.
         */
        /* A zeroed block rather than a null pointer. The read is
         * [fs:[0x20] + 0x250], and this used to be left at 0 so that read
         * landed on guest address 0x250 and returned zero by accident -- which
         * only worked while page zero was mapped. Pointing at real zeroed
         * memory says the same thing to the title and survives that page being
         * unmapped, which is what makes a genuine null dereference visible. */
        #define FAKE_PRCB_VA 0x00761000  /* zeroed KPCR Prcb stand-in */
        memset(XBOX_VA(FAKE_PRCB_VA), 0, 0x400);
        MEM32_INIT(XBOX_FS_BASE + 0x20, FAKE_PRCB_VA);
        #undef FAKE_PRCB_VA

        /*
         * fs:[0x28] - Thread local storage / RW engine context.
         * The RW engine reads [fs:[0x28] + 0x28] to get a pointer
         * to its data area. We allocate a fake structure at 0x00760000
         * (in the BSS area) and a data buffer at 0x00700000.
         */
        #define FAKE_TLS_VA     0x00760000  /* Fake TLS structure (in BSS) */
        #define FAKE_RWDATA_VA  0x00700000  /* RW engine data area (in BSS) */

        MEM32_INIT(XBOX_FS_BASE + 0x28, FAKE_TLS_VA);
        /* TLS[0x28] = pointer to RW data area */
        MEM32_INIT(FAKE_TLS_VA + 0x28, FAKE_RWDATA_VA);

        /*
         * XBE TLS directory.
         *
         * An image with __declspec(thread) data carries one, and on hardware
         * the loader acts on it. Nothing here did, so thread-local access read
         * whatever memory happened to be under fs:[4].
         *
         * Xbox reaches thread-local data through NtTib.StackBase -- fs:[4] --
         * not Win32's fs:[0x2C], and the block sits BELOW that pointer: the
         * image's entry point computes its own index, negative, as
         * -(blocksize/4). Wreckless does this at guest 0x000EB57E and arrives
         * at -5 for its 20-byte block, so [fs:[4] + index*4] is the block's
         * first dword. The rounding below mirrors that arithmetic exactly,
         * because fs:[4] has to land where the title's own index says it is.
         *
         * The index itself is deliberately NOT written here: the title
         * computes and stores it. What the loader owes it is a block in the
         * right place.
         *
         * Slot 0 holds a pointer to per-thread data -- XAPI's SetLastError is
         * [[fs:[4] + index*4] + 4] = err -- so it gets a zeroed block rather
         * than being left NULL, which had SetLastError writing the error code
         * over fs:[4] itself and the next call faulting at guest 0xFFFFFFEF.
         *
         * ponytail: one block for the whole process, not one per thread.
         * Every guest thread therefore shares LastError. Give this a per-thread
         * allocation when a title is observed to care.
         */
        #define FAKE_TLS_BLOCK_VA  0x00770000  /* image TLS data          */
        #define FAKE_TLS_THREAD_VA 0x00770200  /* what slot 0 points at   */
        {
            DWORD tls_dir_va = *(const DWORD *)(xbe + XBE_TLS_ADDR_OFFSET);

            if (tls_dir_va) {
                const uint32_t *tls = (const uint32_t *)XBOX_VA(tls_dir_va);
                uint32_t data_start = tls[0];
                uint32_t data_end   = tls[1];
                uint32_t zero_fill  = tls[4];
                uint32_t init_size  = (data_end > data_start)
                                    ? data_end - data_start : 0;
                uint32_t total      = ((init_size + zero_fill + 0xF) & ~0xFu) + 4;

                memset(XBOX_VA(FAKE_TLS_BLOCK_VA), 0, total);
                memset(XBOX_VA(FAKE_TLS_THREAD_VA), 0, 64);
                if (init_size)
                    memcpy(XBOX_VA(FAKE_TLS_BLOCK_VA),
                           XBOX_VA(data_start), init_size);

                MEM32_INIT(FAKE_TLS_BLOCK_VA, FAKE_TLS_THREAD_VA);
                MEM32_INIT(XBOX_FS_BASE + 0x04, FAKE_TLS_BLOCK_VA + total);

                g_tls_template_va = FAKE_TLS_BLOCK_VA;
                g_tls_total       = total;

                fprintf(stderr, "  TLS: %u-byte block at 0x%08X,"
                        " fs:[4] = 0x%08X (index will be %d)\n",
                        total, FAKE_TLS_BLOCK_VA, FAKE_TLS_BLOCK_VA + total,
                        -(int)(total / 4));
            }
        }
        #undef FAKE_TLS_BLOCK_VA
        #undef FAKE_TLS_THREAD_VA

        fprintf(stderr, "  TIB: fake TIB at VA 0x%X, TLS at 0x%08X, RW data at 0x%08X\n",
                XBOX_FS_BASE, FAKE_TLS_VA, FAKE_RWDATA_VA);

        #undef FAKE_TLS_VA
        #undef FAKE_RWDATA_VA
        #undef MEM32_INIT
        #undef XBOX_VA
    }

    /*
     * Contiguous / physical memory window at 0x80000000.
     *
     * MmAllocateContiguousMemory hands back addresses in this window: physical
     * page P is visible at 0x80000000 + P. Titles that pin buffers at fixed
     * physical addresses then use the whole range, so it has to be backed for
     * its full length - Halo pins 3.4 MB at 0x61000 and 22 MB at 0x3A6000, and
     * with only the fake kernel page mapped here a write walked off the end of
     * it a few pages in.
     *
     * Deliberately NOT a view of the 64 MB RAM mapping. On hardware this window
     * aliases physical RAM, but we load the XBE image into the low addresses of
     * that same region, so aliasing would put a title's pinned pools on top of
     * its own code. Separate storage costs an extra mapping and behaves
     * correctly; nothing here depends on the aliasing.
     *
     * Reserved before the kernel page below, which lives inside it.
     */
    {
        uintptr_t contig_native = XBOX_CONTIG_BASE + g_memory_offset;
        g_contig_memory = VirtualAlloc(
            (LPVOID)contig_native,
            XBOX_CONTIG_SIZE,
            MEM_RESERVE | MEM_COMMIT,
            PAGE_READWRITE
        );
        if (g_contig_memory) {
            fprintf(stderr, "  Contiguous window: %u MB at Xbox VA 0x%08X\n",
                    XBOX_CONTIG_SIZE / (1024 * 1024), XBOX_CONTIG_BASE);
        } else {
            fprintf(stderr, "  WARNING: contiguous window at 0x%08X failed "
                    "(error %lu); pinned physical allocations will fault\n",
                    XBOX_CONTIG_BASE, GetLastError());
        }
    }

    /*
     * NV2A hardware register aperture at 0xFD000000 (16 MB).
     *
     * The GPU's registers are memory-mapped here on real hardware. A title
     * that only calls D3D never notices, but the D3D8 library is linked into
     * the XBE rather than provided by the kernel, so once execution is inside
     * it the register pokes are just loads and stores in recompiled code.
     * Halo faults reading 0xFD001804 during rasterizer_preinitialize, a few
     * instructions after Direct3DCreate8 returns.
     *
     * Backed as ordinary zeroed RAM. That is enough to get through
     * initialisation, and reads returning zero are the benign answer for the
     * status and capability registers touched here.
     *
     * ponytail: plain memory, no register semantics. A spin loop waiting for
     * a bit to *set* would hang rather than fault -- if that shows up, the fix
     * is to bridge the D3D8 entry point that owns the loop, not to start
     * emulating NV2A. Nothing has needed that yet.
     */
    {
        uintptr_t nv2a_native = XBOX_NV2A_BASE + g_memory_offset;
        g_nv2a_memory = VirtualAlloc(
            (LPVOID)nv2a_native,
            XBOX_NV2A_SIZE,
            MEM_RESERVE | MEM_COMMIT,
            PAGE_READWRITE
        );
        /* The pushbuffer survey rides on the same poll, so either
         * variable arms it. */
        s_nv2a_trace = getenv("RECOMP_NV2A_TRACE") != NULL
                    || getenv("RECOMP_PB_SCAN") != NULL
                    || getenv("RECOMP_PB_EXEC") != NULL;
        if (g_nv2a_memory) {
            fprintf(stderr, "  NV2A register aperture: %u MB at Xbox VA "
                    "0x%08X (zeroed, no register semantics)\n",
                    XBOX_NV2A_SIZE / (1024 * 1024), XBOX_NV2A_BASE);
        } else {
            fprintf(stderr, "  WARNING: NV2A aperture at 0x%08X failed "
                    "(error %lu); D3D register access will fault\n",
                    XBOX_NV2A_BASE, GetLastError());
        }
    }

    /*
     * MCPX device apertures.
     *
     * The NV2A block above is not the only hardware the title touches
     * directly. The southbridge devices live higher up:
     *
     *   0xFE800000  APU (audio processing unit)
     *   0xFEC00000  AC97
     *   0xFED00000  USB0 / USB1
     *   0xFEF00000  NIC
     *
     * Halo faults reading 0xFED00000 during input initialisation -- the XDK's
     * USB code talks to the host controller's registers rather than going
     * through a driver. Back the whole span as plain RAM for the same reason
     * the NV2A aperture is backed: a read of zero is survivable, a fault is
     * not.
     *
     * ponytail: no register semantics anywhere in here. If something spins
     * waiting for a bit to set, extend the NV2A ack thread's table rather than
     * emulating the device.
     */
    {
        uintptr_t mcpx_native = XBOX_MCPX_BASE + g_memory_offset;
        g_mcpx_memory = VirtualAlloc(
            (LPVOID)mcpx_native,
            XBOX_MCPX_SIZE,
            MEM_RESERVE | MEM_COMMIT,
            PAGE_READWRITE
        );
        g_mcpx_regs = g_mcpx_memory;
        if (g_mcpx_memory) {
            /* AC'97 codec ready.
             *
             * DirectSound resets the codec by setting a bit in 0xFEC0012C and
             * then polls 0xFEC00130 for bit 8 a thousand times waiting for the
             * codec to come up. On zeroed registers that bit never appears, so
             * the wait times out and DirectSoundCreate returns DSERR_NODRIVER
             * (0x88780078).
             *
             * That failure is not confined to audio. Wreckless initialises its
             * whole engine object behind `if (DirectSoundCreate() >= 0)`, so a
             * failed create skips the initialisation, leaves the object's table
             * pointer null, and the null propagates: a null-derived divisor
             * produces a NaN transform matrix, which produces a garbage index,
             * which crashes. Reporting the codec as present is what lets the
             * engine initialise at all.
             *
             * The aperture is plain memory, so setting the bit once is enough:
             * nothing clears it, and the poll reads it on the first pass. */
            #define MCPX_AC97_CODEC_STATUS 0x00400130u   /* 0xFEC00130 */
            #define MCPX_AC97_CODEC_READY  0x00000100u
            /* Opt-in, and not because it is wrong.
             *
             * Reporting the codec is the correct answer -- DSERR_NODRIVER is
             * not what hardware returns -- but it is only correct as far as it
             * goes. DirectSound then hands the audio DSP a command block in
             * RAM and spins until the DSP clears it, and there is no DSP here,
             * so the title trades a late crash for an early hang: 44 assets
             * loaded and then a fault, versus one asset and a stall in audio
             * init. Until the DSP handshake is answered, the honest default is
             * the failure that gets further, with the correct behaviour one
             * variable away. */
            if (getenv("RECOMP_AC97_READY_NOTRAP")) {
                /* Codec-ready bit only, no MMIO trapping: for hosts without a
                 * fault-based MMIO decoder (POSIX / ARM64). The DSP doorbell
                 * is answered by RECOMP_APU_DSP_ACK instead. */
                *(volatile uint32_t *)((char *)g_mcpx_memory
                                       + MCPX_AC97_CODEC_STATUS)
                    |= MCPX_AC97_CODEC_READY;
                fprintf(stderr, "  AC97: codec reported ready (no MMIO trap)\n");
            } else
            if (getenv("RECOMP_AC97_READY")) {
                /* The APU's registers have to fault so they can be routed to
                 * the emulated APU, which is the half that answers the DSP
                 * handshake. Backed as plain memory the guest's writes go
                 * nowhere the APU can see, so it initialises and then waits
                 * forever. Only the APU's own 512K is unmapped: AC'97 above it
                 * stays plain memory, which is what the codec-ready bit needs.
                 *
                 * Enabled by the same variable, because neither half is any
                 * use without the other. */
                DWORD old_protect;
                if (VirtualProtect((char *)g_mcpx_memory, 0x00080000u,
                                   PAGE_NOACCESS, &old_protect))
                    g_apu_mmio_trapped = 1;
                if (g_apu_mmio_trapped)
                    fprintf(stderr, "  APU: 0x%08X..0x%08X trapped for MMIO\n",
                            XBOX_MCPX_BASE, XBOX_MCPX_BASE + 0x00080000u);
                *(volatile uint32_t *)((char *)g_mcpx_memory
                                       + MCPX_AC97_CODEC_STATUS)
                    |= MCPX_AC97_CODEC_READY;
                fprintf(stderr, "  AC97: codec reported ready at 0x%08X"
                                " (DirectSound will initialise)\n",
                        XBOX_MCPX_BASE + MCPX_AC97_CODEC_STATUS);
            }
            fprintf(stderr, "  MCPX device aperture: %u MB at Xbox VA "
                    "0x%08X (APU/AC97/USB/NIC, zeroed)\n",
                    XBOX_MCPX_SIZE / (1024 * 1024), XBOX_MCPX_BASE);
        } else {
            fprintf(stderr, "  WARNING: MCPX aperture at 0x%08X failed "
                    "(error %lu); USB/audio register access will fault\n",
                    XBOX_MCPX_BASE, GetLastError());
        }
    }

    /* Flash ROM aperture -- see XBOX_FLASH_BASE for why. */
    {
        uintptr_t flash_native = XBOX_FLASH_BASE + g_memory_offset;

        g_flash_memory = VirtualAlloc(
            (LPVOID)flash_native,
            XBOX_FLASH_SIZE,
            MEM_RESERVE | MEM_COMMIT,
            PAGE_READWRITE
        );
        if (g_flash_memory) {
            fprintf(stderr, "  Flash ROM aperture: %u MB at Xbox VA "
                    "0x%08X (zeroed, not a real BIOS image)\n",
                    XBOX_FLASH_SIZE / (1024 * 1024), XBOX_FLASH_BASE);
        } else {
            fprintf(stderr, "  WARNING: flash aperture at 0x%08X failed "
                    "(error %lu); a title reading flash will fault\n",
                    XBOX_FLASH_BASE, GetLastError());
        }
    }

    if (g_nv2a_memory) {
        xbox_Nv2aAckStart();
    }

    /*
     * Allocate a page at Xbox kernel address space (0x80010000).
     *
     * RenderWare's Xbox driver code (xbcache.c) reads MEM32(0x8001003C)
     * to parse the Xbox kernel's PE header and find the INIT section for
     * CPU cache line sizing. On PC, we provide a minimal fake PE header
     * with 0 sections so the function gracefully skips the cache init.
     *
     * The actual native address is 0x80010000 + g_memory_offset.
     */
    {
        #define XBOX_KERNEL_BASE 0x80010000u
        #define KERNEL_PAGE_SIZE 4096
        uintptr_t kernel_native = XBOX_KERNEL_BASE + g_memory_offset;
        /* Already committed if the contiguous window above succeeded -
         * 0x80010000 sits inside it - so just use that storage. */
        g_kernel_memory = g_contig_memory
            ? (void *)kernel_native
            : VirtualAlloc((LPVOID)kernel_native, KERNEL_PAGE_SIZE,
                           MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (g_kernel_memory) {
            /* Zero-fill then set e_lfanew = 0x80 (offset to PE header).
             * With the rest zeroed, NumberOfSections = 0 and the INIT
             * section search finds nothing, which is the safe path. */
            memset(g_kernel_memory, 0, KERNEL_PAGE_SIZE);
            *(uint32_t *)((uint8_t *)g_kernel_memory + 0x3C) = 0x80;  /* e_lfanew */
            fprintf(stderr, "  Kernel: fake PE header at Xbox VA 0x%08X (native %p)\n",
                    XBOX_KERNEL_BASE, g_kernel_memory);
        } else {
            fprintf(stderr, "  WARNING: could not map Xbox kernel VA 0x%08X\n",
                    XBOX_KERNEL_BASE);
        }
        #undef XBOX_KERNEL_BASE
        #undef KERNEL_PAGE_SIZE
    }

    /* Initialize the dynamic heap. */
    fprintf(stderr, "  Heap: %u MB at Xbox VA 0x%08X-0x%08X\n",
            (unsigned)((XBOX_HEAP_TOP - XBOX_HEAP_BASE) / (1024 * 1024)),
            XBOX_HEAP_BASE, XBOX_HEAP_TOP);

    /*
     * Map mirror views of the 64 MB region.
     *
     * On retail Xbox, physical RAM wraps at 64 MB due to the 26-bit
     * address bus. Address 0x04070000 reads the same data as 0x00070000.
     * The RenderWare engine's memory walker crosses 64 MB and accesses
     * mirrored data for an extended walk covering 256+ MB of virtual
     * addresses. Game init code also writes large data structures past
     * 64 MB that on real hardware wrap into physical RAM.
     *
     * We map additional views of the SAME file mapping section at 64 MB
     * intervals. All views alias the same physical pages, so reads and
     * writes at any mirror address correctly access the base data.
     */
    {
        int mirrors_ok = 0;
        /* The tiled aperture is a specific architectural alias -- physical RAM
         * a second time at 0xF0000000, which is where titles render -- while
         * these mirrors are a generic emulation of the address wrap. When the
         * mapped size is large enough that a mirror would cover 0xF0000000,
         * the mirror wins the address and the tiled mapping fails with
         * ERROR_INVALID_ADDRESS; Half-Life 2 then faults on its first surface
         * write. The specific alias is worth more than one wrap mirror, so
         * skip any that would overlap it.
         *
         * Guest addresses, not host: mirror m covers guest
         * (m + 1) * g_memory_size. */
        uint64_t tiled_lo = XBOX_TILED_BASE;
        uint64_t tiled_hi = tiled_lo + xbox_TiledApertureSize();

        for (int m = 0; m < XBOX_NUM_MIRRORS; m++) {
            uintptr_t mirror_base = (uintptr_t)g_memory_base +
                                    (uintptr_t)(m + 1) * g_memory_size;
            uint64_t guest_lo = (uint64_t)(m + 1) * g_memory_size;
            uint64_t guest_hi = guest_lo + g_memory_size;

            if (guest_lo < tiled_hi && tiled_lo < guest_hi) {
                fprintf(stderr, "  Mirror %d: skipped, overlaps the tiled"
                                " aperture at 0x%08X\n",
                        m + 1, (unsigned)XBOX_TILED_BASE);
                continue;
            }
            g_mirror_views[m] = MapViewOfFileEx(
                g_mapping_handle,
                FILE_MAP_ALL_ACCESS,
                0, 0,
                g_memory_size,
                (LPVOID)mirror_base
            );
            if (g_mirror_views[m]) {
                mirrors_ok++;
            } else {
                fprintf(stderr, "  Mirror %d: FAILED at %p (error %lu)\n",
                        m + 1, (void *)mirror_base, GetLastError());
            }
        }
        fprintf(stderr, "  RAM mirror: %d/%d views mapped (covers %d MB)\n",
                mirrors_ok, XBOX_NUM_MIRRORS,
                (int)((mirrors_ok + 1) * g_memory_size / (1024 * 1024)));
    }

    /*
     * Tiled / write-combined aperture at 0xF0000000.
     *
     * The NV2A exposes physical RAM a second time here and titles render
     * through it. Wreckless's first surface write goes to guest 0xF1954000 --
     * the tiled alias of physical 0x01954000, already inside our RAM -- and
     * faulted because nothing was mapped there.
     *
     * A view of the same section rather than fresh storage: the title writes a
     * surface through the tiled address and reads it back through the normal
     * one, so the two have to be the same bytes. That is the whole reason the
     * RAM lives in a file mapping.
     */
    {
        uintptr_t tiled_native = XBOX_TILED_BASE + g_memory_offset;
        size_t tiled_size = xbox_TiledApertureSize();
        g_tiled_view = MapViewOfFileEx(
            g_mapping_handle,
            FILE_MAP_ALL_ACCESS,
            0, 0,
            tiled_size,
            (LPVOID)tiled_native
        );
        if (g_tiled_view) {
            /* Prove the alias rather than assert it. Everything the title
             * renders goes through this window and is read back through the
             * physical address, so if the two are not the same bytes the GPU
             * sees empty buffers and the screen stays black -- with nothing
             * anywhere to say why. One write and one read turns that into a
             * startup line. */
            {
                volatile uint32_t *via_tiled =
                    (volatile uint32_t *)((uintptr_t)(XBOX_TILED_BASE + 0x1000)
                                          + g_memory_offset);
                volatile uint32_t *via_ram =
                    (volatile uint32_t *)((uintptr_t)0x1000 + g_memory_offset);
                uint32_t saved = *via_ram;

                *via_tiled = 0xA5C30F17u;
                if (*via_ram != 0xA5C30F17u)
                    fprintf(stderr, "  WARNING: tiled aperture does NOT alias"
                            " RAM (wrote A5C30F17, read %08X) -- rendering"
                            " will read empty buffers\n", *via_ram);
                else
                    fprintf(stderr, "  Tiled aperture alias verified\n");
                *via_ram = saved;
            }
            fprintf(stderr, "  Tiled aperture: %u MB at Xbox VA 0x%08X"
                    " (aliases RAM)\n",
                    (unsigned)(g_memory_size / (1024 * 1024)),
                    XBOX_TILED_BASE);
        } else {
            fprintf(stderr, "  WARNING: tiled aperture at 0x%08X failed"
                    " (error %lu); rendering writes will fault\n",
                    XBOX_TILED_BASE, GetLastError());
        }
    }

    fprintf(stderr, "xbox_MemoryLayoutInit: complete\n");
    return TRUE;
}

/*
 * Make every RAM mirror read-only, for finding writes that reach low memory
 * through an alias.
 *
 * Xbox RAM is visible at 28 virtual addresses that alias the same pages, so a
 * store to 0x04000004 changes Xbox VA 4 without ever touching VA 4. Both a
 * page-protection watchpoint and a DR0 hardware watchpoint on VA 4 therefore
 * report nothing while the memory demonstrably changes -- which is exactly
 * what happened chasing Halo's fs:[4] corruption.
 *
 * Debug aid, not part of normal startup: a title that legitimately writes
 * through a mirror will fault here too, and the fault address names the alias
 * and the code.
 */
void xbox_ProtectMirrorsForDebug(void)
{
    int n = 0;
    for (int m = 0; m < XBOX_NUM_MIRRORS; m++) {
        DWORD old;
        if (g_mirror_views[m] &&
            VirtualProtect(g_mirror_views[m], g_memory_size,
                           PAGE_READONLY, &old)) {
            n++;
        }
    }
    fprintf(stderr, "  Mirrors: %d/%d made read-only (debug)\n",
            n, XBOX_NUM_MIRRORS);
}

void xbox_MemoryLayoutShutdown(void)
{
    if (g_kernel_memory) {
        VirtualFree(g_kernel_memory, 0, MEM_RELEASE);
        g_kernel_memory = NULL;
    }
    if (g_nv2a_ack_thread) {
        InterlockedExchange(&g_nv2a_ack_stop, 1);
        WaitForSingleObject(g_nv2a_ack_thread, 1000);
        CloseHandle(g_nv2a_ack_thread);
        g_nv2a_ack_thread = NULL;
    }
    if (g_nv2a_keeper_thread) {           /* stops with the ack thread's flag */
        WaitForSingleObject(g_nv2a_keeper_thread, 1000);
        CloseHandle(g_nv2a_keeper_thread);
        g_nv2a_keeper_thread = NULL;
    }
    if (g_nv2a_memory) {
        VirtualFree(g_nv2a_memory, 0, MEM_RELEASE);
        g_nv2a_memory = NULL;
    }
    /* Unmap mirror views first */
    for (int m = 0; m < XBOX_NUM_MIRRORS; m++) {
        if (g_mirror_views[m]) {
            UnmapViewOfFile(g_mirror_views[m]);
            g_mirror_views[m] = NULL;
        }
    }
    /* Unmap base view */
    if (g_memory_base) {
        UnmapViewOfFile(g_memory_base);
        g_memory_base = NULL;
        g_memory_size = 0;
    }
    /* Close file mapping handle */
    if (g_mapping_handle) {
        CloseHandle(g_mapping_handle);
        g_mapping_handle = NULL;
    }
    fprintf(stderr, "xbox_MemoryLayoutShutdown: released\n");
}

/* Bump allocator for pure address-space reservations, above RAM.
 *
 * A MEM_RESERVE costs no memory on real hardware -- it takes address space out
 * of a 4 GB range, not pages out of the 64 MB the console has -- so titles
 * reserve far more than exists and commit a fraction. Satisfying that out of
 * the RAM heap does not work: Half-Life 2 asks for 128 MB and then 200 MB, and
 * clamping those to what the heap can back left it sub-allocating across a
 * range it believed it owned, walking past the top of RAM and aliasing low
 * memory through the mirrors.
 *
 * So reservations come from the mapped space *above* RAM instead. Those pages
 * are already backed and distinct, nothing else hands them out, and a commit
 * inside one is a no-op because it is real memory already.
 *
 * Returns 0 when the mapping is no larger than RAM -- the default for titles
 * that never call xbox_SetMapSize -- which leaves the old behaviour untouched.
 *
 * ponytail: a bump allocator with no free. A reservation is address space, the
 * range is large, and a title that reserves and releases repeatedly would need
 * a real allocator; none has yet.
 */
static uint32_t g_reserve_next;

uint32_t xbox_ReserveAlloc(uint32_t size, uint32_t align)
{
    uint32_t base;

    if (g_memory_size <= g_xbox_total_ram || size == 0)
        return 0;
    if (!align)
        align = 4096;
    if (!g_reserve_next)
        g_reserve_next = (uint32_t)g_xbox_total_ram;

    base = (g_reserve_next + align - 1) & ~(align - 1);
    if ((size_t)base + size > g_memory_size)
        return 0;
    g_reserve_next = base + size;
    return base;
}

BOOL xbox_IsXboxAddress(uintptr_t address)
{
    return (address >= XBOX_BASE_ADDRESS &&
            address < XBOX_BASE_ADDRESS + g_memory_size);
}

void *xbox_GetMemoryBase(void)
{
    return g_memory_base;
}

ptrdiff_t xbox_GetMemoryOffset(void)
{
    return g_memory_offset;
}

/* ── Dynamic heap allocator ────────────────────────────────
 *
 * Simple bump allocator for MmAllocateContiguousMemory and similar.
 * Returns Xbox VAs within the mapped region so MEM32() works correctly.
 * No free support (bump-only for now).
 */
static uint32_t g_heap_next = XBOX_HEAP_BASE;
uint32_t g_heap_next_for_check(void) { return g_heap_next; }

static int g_heap_alloc_count = 0;

/* Block table backing xbox_HeapFree. A bump pointer alone never reclaims,
 * which is fine for a title that allocates once and fatal for a debug build
 * that churns. Flat array rather than an intrusive list: allocations come back
 * in bump order, so index order is address order and coalescing is a
 * neighbour check. */
#define XBOX_HEAP_MAX_BLOCKS 65536
static struct { uint32_t addr; uint32_t size; uint8_t free; }
    g_heap_blocks[XBOX_HEAP_MAX_BLOCKS];
static int g_heap_block_count = 0;

/* RECOMP_HEAP_CHECK=1: verify the block table after every operation --
 * address order, no overlap, nothing past the bump pointer. */
static void heap_check(const char *where)
{
    static int on = -1;
    extern uint32_t g_heap_next_for_check(void);
    if (on < 0) on = getenv("RECOMP_HEAP_CHECK") ? 1 : 0;
    if (!on) return;
    for (int i = 0; i < g_heap_block_count; i++) {
        uint32_t a = g_heap_blocks[i].addr, e = a + g_heap_blocks[i].size;
        int bad = 0;
        if (g_heap_blocks[i].size == 0) bad = 1;
        if (i + 1 < g_heap_block_count && e > g_heap_blocks[i + 1].addr) bad = 2;
        if (e > g_heap_next_for_check()) bad = 3;
        if (bad) {
            fprintf(stderr, "[HEAPCHK] %s: block %d addr=%08X size=%u free=%d violates rule %d (next=%08X)\n",
                    where, i, a, g_heap_blocks[i].size, g_heap_blocks[i].free, bad,
                    i + 1 < g_heap_block_count ? g_heap_blocks[i + 1].addr : 0);
            fflush(stderr);
            abort();
        }
    }
}

/*
 * Simulated stacks for spawned threads.
 *
 * The main thread owns the top of the XBOX_STACK region and grows down; worker
 * stacks are carved from the bottom upward so the two cannot meet until the
 * whole 8 MB is gone. Xbox VAs, not host memory: recompiled code addresses its
 * stack through MEM32() like any other Xbox pointer.
 */
uint32_t xbox_HeapAlloc(uint32_t size, uint32_t alignment);

#define XBOX_THREAD_STACK_SIZE  (512 * 1024)
#define XBOX_MAX_THREAD_STACKS  8

static int g_thread_stacks_used = 0;

/* A TIB and TLS block for a newly spawned guest thread.
 *
 * A TIB is per-thread on the console and was per-process here: one address,
 * 0x1000, for everyone. Two things live in it that must not be shared. fs:[0]
 * is the SEH chain head, so two threads unwinding at once walk each other's
 * frames. fs:[4] points at the image's TLS block, whose slot 0 is the CRT's
 * per-thread data -- errno, the locale, and the bookkeeping _lock() uses to
 * decide who owns which lock.
 *
 * Half-Life 2 deadlocked on the last of those: two threads inside _lock(),
 * each holding the CRT lock the other was waiting for, because "which thread
 * am I" was a single shared answer.
 *
 * The new block is a copy of the template the loader built, so a thread starts
 * with the image's initialised thread-local data rather than zeros, and its
 * own per-thread structure behind slot 0.
 */
uint32_t xbox_AllocThreadTib(void)
{
    /* XBOX_VA is scoped to the loader; the same arithmetic, spelled here. */
    #define TIB_VA(va) ((void *)((uintptr_t)(va) + g_memory_offset))
    const uint32_t tib_size = 0x40;
    /* fs:[0x28] and what it points at.
     *
     * The TIB is copied wholesale so a new thread inherits the fields the
     * title filled in, and that copy brought fs:[0x28] with it -- one RW
     * engine context, at one address, for every thread. Everything hanging
     * off a TIB is per-thread on the console, and this is no exception: six
     * threads sharing one context is six threads overwriting each other's
     * pointers in it, which surfaces as a wild address read out of it much
     * later with nothing to connect it to the cause.
     *
     * Sized generously and zeroed, because what the engine keeps in there is
     * not documented anywhere we can read; too much costs a few kilobytes per
     * thread, too little costs a corruption that looks like something else. */
    const uint32_t ctx_size = 0x100;      /* the fs:[0x28] structure */
    const uint32_t rw_size  = 0x1000;     /* the data area it points at */
    uint32_t tib, block, thread_data, total, ctx, rw;

    if (!g_tls_total)
        return 0;                    /* image has no TLS; nothing to copy */

    total = g_tls_total;
    tib = xbox_HeapAlloc(tib_size + total + g_tls_thread_size
                         + ctx_size + rw_size, 16);
    if (!tib)
        return 0;
    block       = tib + tib_size;
    thread_data = block + total;
    ctx         = thread_data + g_tls_thread_size;
    rw          = ctx + ctx_size;

    /* The TIB itself, copied so stack bounds and the fields the title filled
     * in are inherited, then the two that must not be. */
    memcpy(TIB_VA(tib), TIB_VA(XBOX_TIB_MAIN), tib_size);
    memcpy(TIB_VA(block), TIB_VA(g_tls_template_va), total);
    memset(TIB_VA(thread_data), 0, g_tls_thread_size);

    *(uint32_t *)TIB_VA(tib + 0x00) = 0xFFFFFFFFu;   /* own SEH chain    */
    *(uint32_t *)TIB_VA(block)      = thread_data;   /* slot 0           */
    *(uint32_t *)TIB_VA(tib + 0x04) = block + total; /* fs:[4], see above*/

    /* This thread's own RW engine context, copied from the main thread's so
     * any field the loader set is inherited, then repointed at its own data
     * area. */
    {
        uint32_t main_ctx = *(const uint32_t *)TIB_VA(XBOX_TIB_MAIN + 0x28);
        memset(TIB_VA(ctx), 0, ctx_size);
        if (main_ctx)
            memcpy(TIB_VA(ctx), TIB_VA(main_ctx), ctx_size);
        memset(TIB_VA(rw), 0, rw_size);
        *(uint32_t *)TIB_VA(ctx + 0x28) = rw;
        *(uint32_t *)TIB_VA(tib + 0x28) = ctx;
    }

    return tib;
    #undef TIB_VA
}

uint32_t xbox_AllocThreadStack(void)
{
    uint32_t base;

    if (g_thread_stacks_used >= XBOX_MAX_THREAD_STACKS) {
        return 0;
    }

    /* From the heap, not from XBOX_STACK_BASE.
     *
     * The stack region begins at 0x00780000, which is fine only while the
     * title's image ends below that. Half-Life 2's image runs to 0x009B68C0,
     * so the first thread stack (0x00780000..0x00800000) landed inside its
     * .rdata and .data: the worker spawned during engine init wrote its
     * frames over the game's own static data. Nothing faults -- the pages are
     * mapped and writable -- so it shows up later as globals that were
     * correct when written and wrong when read.
     *
     * The heap already starts above the image and knows how big it is, so
     * taking slices from it is correct for any image size instead of only
     * for small ones.
     */
    base = xbox_HeapAlloc(XBOX_THREAD_STACK_SIZE, 4096);
    if (!base)
        return 0;
    g_thread_stacks_used++;

    /* Top of the slice, 16-byte aligned, growing down. */
    return base + XBOX_THREAD_STACK_SIZE - 16;
}

/* Give a worker's stack back when the worker ends.
 *
 * The counter used to only ever go up, so a title that creates and destroys
 * threads ran the pool dry no matter how few were alive at once. The Xbox
 * Dashboard spawns one worker per ambient WAV and terminates it before loading
 * the next; after XBOX_MAX_THREAD_STACKS files the pool was empty and
 * PsCreateSystemThreadEx fell back to running the worker inline. That fallback
 * is a deadlock here rather than a slowdown: the worker ran to completion
 * before the caller reached its wait, so the main thread then waited forever on
 * events whose only signaller had already finished. It looked like an audio
 * hang, three layers away from the cause.
 *
 * Takes the value AllocThreadStack returned, so callers never do the arithmetic.
 */
void xbox_FreeThreadStack(uint32_t stack_top)
{
    if (!stack_top)
        return;
    xbox_HeapFree(stack_top + 16 - XBOX_THREAD_STACK_SIZE);
    if (g_thread_stacks_used > 0)
        g_thread_stacks_used--;
}

/* Allocator over the contiguous window mapped at XBOX_CONTIG_BASE.
 *
 * MmAllocateContiguousMemory hands back physical memory, and on Xbox physical
 * page P is visible at 0x80000000 + P. Drivers rely on that being an exact
 * round trip: Xbox D3D writes its pushbuffer position to the NV2A as
 * `VA & 0x0FFFFFFF` and reads the GPU's position back as `GET | 0x80000000`,
 * then compares the two. That holds for any address in this window and for
 * nothing in the general heap, whose position depends on what the title
 * reserved first -- Half-Life 2 reserves 128 MB and then 200 MB before D3D
 * allocates its pushbuffer, which put the buffer at 0x15782000 and left the
 * engine comparing 0x857844C0 against it forever.
 *
 * Grows up from the base; XBOX_GPU_INSTANCE_DEFAULT is carved off the top by
 * the GPU-instance bridge, so the two do not meet until the window is full.
 *
 * It used to be a bump pointer that never gave anything back, on the theory
 * that contiguous blocks are framebuffers and pushbuffers a title allocates
 * once. JSRF's D3D allocates every texture and vertex buffer here
 * (XPhysicalAlloc, sub_001A0E3E) and releases them on every stage change
 * (XPhysicalFree, sub_001A0E8B, nine MmFreeContiguousMemory call sites) --
 * and MmFreeContiguousMemory went to the general heap's free, which did not
 * know these addresses and dropped them. After the tutorial the stage reload
 * found the whole 64 MB spent: 373 allocations refused, every texture and
 * vertex buffer of the next scene missing, and the DJ K scene drew one quad a
 * frame on a black screen.
 *
 * Same shape as the heap: an address-ordered block table, best fit, and
 * coalescing on free. Whole pages, because that is what the console hands
 * out and what MmQueryAllocationSize reports. */
#define XBOX_CONTIG_MAX_BLOCKS 16384
static struct { uint32_t addr, size, serial; uint8_t free; }
    g_contig_blocks[XBOX_CONTIG_MAX_BLOCKS];
static uint32_t g_contig_serial;   /* numbers each allocation, see BlockSerial */
static int      g_contig_block_count = 0;
static uint32_t g_contig_next = XBOX_CONTIG_BASE;   /* bump pointer          */
static uint32_t g_contig_high = XBOX_CONTIG_BASE;   /* never moves back down */
static uint32_t g_contig_live = 0;                  /* bytes handed out now  */
static uint32_t g_contig_nalloc, g_contig_nfree, g_contig_nreuse;

static void contig_insert(int idx, uint32_t addr, uint32_t size, int is_free)
{
    if (g_contig_block_count >= XBOX_CONTIG_MAX_BLOCKS) return;
    memmove(&g_contig_blocks[idx + 1], &g_contig_blocks[idx],
            (size_t)(g_contig_block_count - idx) * sizeof g_contig_blocks[0]);
    g_contig_blocks[idx].addr = addr;
    g_contig_blocks[idx].size = size;
    g_contig_blocks[idx].free = (uint8_t)is_free;
    g_contig_blocks[idx].serial = is_free ? 0 : ++g_contig_serial;
    g_contig_block_count++;
}

static void contig_remove(int idx)
{
    memmove(&g_contig_blocks[idx], &g_contig_blocks[idx + 1],
            (size_t)(g_contig_block_count - idx - 1) * sizeof g_contig_blocks[0]);
    g_contig_block_count--;
}

/* Index of the block containing va, or -1. Blocks are in address order. */
static int contig_find(uint32_t va)
{
    int lo = 0, hi = g_contig_block_count - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        uint32_t a = g_contig_blocks[mid].addr;
        if (va < a) hi = mid - 1;
        else if (va >= a + g_contig_blocks[mid].size) lo = mid + 1;
        else return mid;
    }
    return -1;
}

static void contig_log(const char *what, uint32_t va, uint32_t size)
{
    uint32_t n = g_contig_nalloc + g_contig_nfree;
    if (n <= 24 || (n % 512) == 0) {
        fprintf(stderr, "  [CONTIG] %s 0x%08X %u bytes -- live %u KB, high-water %u KB,"
                        " %u allocs (%u reused) %u frees, %d blocks\n",
                what, va, size, g_contig_live / 1024,
                (g_contig_high - XBOX_CONTIG_BASE) / 1024,
                g_contig_nalloc, g_contig_nreuse, g_contig_nfree,
                g_contig_block_count);
        fflush(stderr);
    }
}

uint32_t xbox_ContiguousAlloc(uint32_t size, uint32_t alignment)
{
    uint32_t result, limit;
    int i, best = -1;
    uint32_t best_waste = 0xFFFFFFFFu;

    if (alignment < 4096) alignment = 4096;
    if (alignment & (alignment - 1)) alignment = 4096;   /* not a power of two */
    if (!size) size = 1;
    if (size > XBOX_CONTIG_SIZE) {
        fprintf(stderr, "  [CONTIG] refused %u bytes: larger than the window\n", size);
        return 0;
    }
    size = (size + 4095u) & ~4095u;

    /* Best fit over the freed blocks first. */
    for (i = 0; i < g_contig_block_count; i++) {
        uint32_t a, e, start, waste;
        if (!g_contig_blocks[i].free) continue;
        a = g_contig_blocks[i].addr;
        e = a + g_contig_blocks[i].size;
        start = (a + alignment - 1) & ~(alignment - 1);
        if (start < a || start >= e || e - start < size) continue;
        waste = g_contig_blocks[i].size - size;
        if (waste < best_waste) { best_waste = waste; best = i; if (!waste) break; }
    }
    if (best >= 0 && g_contig_block_count + 2 <= XBOX_CONTIG_MAX_BLOCKS) {
        uint32_t a = g_contig_blocks[best].addr;
        uint32_t e = a + g_contig_blocks[best].size;
        uint32_t start = (a + alignment - 1) & ~(alignment - 1);
        int idx = best;
        if (start > a) {                 /* leading slack stays free */
            g_contig_blocks[best].size = start - a;
            contig_insert(best + 1, start, e - start, 1);
            idx = best + 1;
        }
        if (e - start > size)            /* trailing remainder stays free */
            contig_insert(idx + 1, start + size, e - start - size, 1);
        g_contig_blocks[idx].addr = start;
        g_contig_blocks[idx].size = size;
        g_contig_blocks[idx].free = 0;
        g_contig_blocks[idx].serial = ++g_contig_serial;
        g_contig_live += size;
        g_contig_nalloc++; g_contig_nreuse++;
        memset((void *)((uintptr_t)start + g_memory_offset), 0, size);
        contig_log("alloc (reused)", start, size);
        return start;
    }

    /* Otherwise from the top. */
    result = (g_contig_next + alignment - 1) & ~(alignment - 1);
    limit = XBOX_CONTIG_BASE + XBOX_CONTIG_SIZE - XBOX_GPU_INSTANCE_DEFAULT;
    if (result < g_contig_next || result > limit || limit - result < size
     || g_contig_block_count + 2 > XBOX_CONTIG_MAX_BLOCKS) {
        fprintf(stderr, "  [CONTIG] arena exhausted (%u requested, %u of %u used;"
                        " %u KB live, %u allocs %u frees, %d blocks)\n",
                size, g_contig_next - XBOX_CONTIG_BASE,
                (unsigned)XBOX_CONTIG_SIZE, g_contig_live / 1024,
                g_contig_nalloc, g_contig_nfree, g_contig_block_count);
        fflush(stderr);
        return 0;
    }
    /* The alignment gap in front of an aligned block becomes a free block of
     * its own, so a later small allocation can use it. RECOMP_CONTIG_NOGAPS=1
     * leaves gaps unused, as the old bump allocator did. (For a while this
     * defaulted to unused, on the suspicion that the audio side wrote past
     * its blocks into the gaps and silenced the tutorial; the silence came
     * from a file-size query failing -- see xbox_dir_context_release -- and
     * happened with the gaps unused too.) */
    { static int nogap = -1;
      if (nogap < 0) nogap = getenv("RECOMP_CONTIG_NOGAPS") ? 1 : 0;
      if (result > g_contig_next)
          contig_insert(g_contig_block_count, g_contig_next, result - g_contig_next, nogap ? 0 : 1); }
    contig_insert(g_contig_block_count, result, size, 0);
    g_contig_next = result + size;
    if (g_contig_next > g_contig_high) g_contig_high = g_contig_next;
    g_contig_live += size;
    g_contig_nalloc++;
    memset((void *)((uintptr_t)result + g_memory_offset), 0, size);
    contig_log("alloc", result, size);
    return result;
}

/* Give a block back. Returns 1 if va is a block this allocator handed out
 * (and it is now free), 0 if it is not one of ours -- the caller then knows
 * to try the general heap. */
int xbox_ContiguousFree(uint32_t va)
{
    int i;
    uint32_t size;

    if (va < XBOX_CONTIG_BASE || va >= XBOX_CONTIG_BASE + XBOX_CONTIG_SIZE)
        return 0;
    i = contig_find(va);
    if (i < 0 || g_contig_blocks[i].free || g_contig_blocks[i].addr != va) {
        static int said;
        if (said++ < 16)
            fprintf(stderr, "  [CONTIG] free of 0x%08X: not the start of a live block\n", va);
        return i >= 0;   /* inside the window: not the heap's either */
    }
    size = g_contig_blocks[i].size;
    /* RECOMP_CONTIG_NOREUSE=1: keep every block, as the bump allocator did.
     * For telling whether a fault is caused by memory being reused. */
    { static int noreuse = -1;
      if (noreuse < 0) noreuse = getenv("RECOMP_CONTIG_NOREUSE") ? 1 : 0;
      if (noreuse) { g_contig_nfree++; return 1; } }
    g_contig_blocks[i].free = 1;
    g_contig_blocks[i].serial = 0;
    g_contig_live -= size;
    g_contig_nfree++;
    if (i + 1 < g_contig_block_count && g_contig_blocks[i + 1].free
     && g_contig_blocks[i].addr + g_contig_blocks[i].size == g_contig_blocks[i + 1].addr) {
        g_contig_blocks[i].size += g_contig_blocks[i + 1].size;
        contig_remove(i + 1);
    }
    if (i > 0 && g_contig_blocks[i - 1].free
     && g_contig_blocks[i - 1].addr + g_contig_blocks[i - 1].size == g_contig_blocks[i].addr) {
        g_contig_blocks[i - 1].size += g_contig_blocks[i].size;
        contig_remove(i);
        i--;
    }
    /* A free block at the very top gives its space back to the bump pointer. */
    if (i == g_contig_block_count - 1
     && g_contig_blocks[i].addr + g_contig_blocks[i].size == g_contig_next) {
        g_contig_next = g_contig_blocks[i].addr;
        contig_remove(i);
    }
    contig_log("free", va, size);
    return 1;
}

/* Which allocation the address belongs to right now: a number no other
 * allocation has had, or 0 for memory nobody holds. A GPU backend that
 * cached something about this memory -- a render target it drew into --
 * keeps the number, and a different one later means the title freed that
 * memory and it now holds something else. */
uint32_t xbox_ContiguousBlockSerial(uint32_t va)
{
    int i = contig_find(va);
    if (i < 0 || g_contig_blocks[i].free) return 0;
    return g_contig_blocks[i].serial;
}

/* Bytes from va to the end of its live block (MmQueryAllocationSize), or 0. */
uint32_t xbox_ContiguousBlockSize(uint32_t va)
{
    int i = contig_find(va);
    if (i < 0 || g_contig_blocks[i].free) return 0;
    return g_contig_blocks[i].size - (va - g_contig_blocks[i].addr);
}

/* How far into the window anything has ever been handed out.
 *
 * Lets a caller holding a physical address decide whether it names contiguous
 * memory this runtime allocated. The pushbuffer executor needs exactly that:
 * a surface offset is physical, and only the window makes it addressable.
 * A high-water mark rather than the current top, so an address stays
 * classified the same way after the block around it is freed. */
uint32_t xbox_ContiguousAllocatedBytes(void)
{
    return g_contig_high - XBOX_CONTIG_BASE;
}


uint32_t g_heap_next_for_check(void);

uint32_t xbox_HeapAlloc(uint32_t size, uint32_t alignment)
{
    uint32_t result;

    if (alignment < 4) alignment = 4;
    heap_check("alloc-entry");

    /* Enforce minimum allocation size.
     * The Xbox D3D8 code sometimes computes resource sizes from GPU
     * capabilities that return 0 (since we don't have real NV2A hardware),
     * resulting in zero-size allocations. With a bump allocator, these all
     * return the same address, causing overlapping structures. Enforce a
     * minimum of 4096 bytes so each allocation gets its own memory. */
    if (size < 16) size = 16;

    /* Reuse a freed block first. Without this the heap only ever grows: Halo's
     * debug build allocates and releases heavily through init, exhausted all
     * 48 MB in 4,726 allocations, and its second D3D CreateDevice then failed
     * with E_OUTOFMEMORY -- which the title reports by clearing
     * global_d3d_device, so the rasterizer asserts and startup stops. */
    /* Best fit over the free list, splitting the remainder off as its own
     * free block. First-fit-whole-block was what ran before, and it handed a
     * 16-byte request the first free block that fit -- a released 4 MB file
     * buffer, say -- so the heap fragmented into a few huge "live" blocks
     * holding tiny objects and JSRF's next 8 MB stage load found 45 MB in use
     * and nothing contiguous. Blocks stay in address order (the split
     * remainder is inserted right after its parent) so coalescing in
     * xbox_HeapFree keeps working by index. */
    {
        int best = -1;
        uint32_t best_waste = 0xFFFFFFFFu;
        static int no_reuse = -1;
        if (no_reuse < 0) no_reuse = getenv("RECOMP_HEAP_NO_REUSE") ? 1 : 0;
        for (int i = 0; !no_reuse && i < g_heap_block_count; i++) {
            uint32_t start, end, waste;
            if (!g_heap_blocks[i].free || !g_heap_blocks[i].size)
                continue;
            start = (g_heap_blocks[i].addr + alignment - 1) & ~(alignment - 1);
            end = g_heap_blocks[i].addr + g_heap_blocks[i].size;
            if (start < g_heap_blocks[i].addr || start + size > end || start + size < start)
                continue;
            waste = g_heap_blocks[i].size - size;
            if (waste < best_waste) { best_waste = waste; best = i; }
            if (waste == 0) break;
        }
        if (best >= 0) {
            uint32_t start = (g_heap_blocks[best].addr + alignment - 1) & ~(alignment - 1);
            uint32_t bend = g_heap_blocks[best].addr + g_heap_blocks[best].size;
            uint32_t head = start - g_heap_blocks[best].addr;
            uint32_t tail = bend - (start + size);
            int idx = best;
            if (head >= 16 && g_heap_block_count < XBOX_HEAP_MAX_BLOCKS) {
                /* leading alignment slack stays free, block moves after it */
                memmove(&g_heap_blocks[best + 2], &g_heap_blocks[best + 1],
                        (size_t)(g_heap_block_count - best - 1) * sizeof g_heap_blocks[0]);
                g_heap_block_count++;
                g_heap_blocks[best].size = head;
                g_heap_blocks[best].free = 1;
                idx = best + 1;
                g_heap_blocks[idx].addr = start;
                g_heap_blocks[idx].size = size + tail;
                g_heap_blocks[idx].free = 1;
            } else if (head) {
                /* too small to track: absorb into this block */
                size += head;
                start = g_heap_blocks[best].addr;
                tail = bend - (start + size);
            }
            if (tail >= 16 && g_heap_block_count < XBOX_HEAP_MAX_BLOCKS) {
                memmove(&g_heap_blocks[idx + 2], &g_heap_blocks[idx + 1],
                        (size_t)(g_heap_block_count - idx - 1) * sizeof g_heap_blocks[0]);
                g_heap_block_count++;
                g_heap_blocks[idx + 1].addr = start + size;
                g_heap_blocks[idx + 1].size = tail;
                g_heap_blocks[idx + 1].free = 1;
                g_heap_blocks[idx].size = size;
            }
            g_heap_blocks[idx].addr = start;
            g_heap_blocks[idx].free = 0;
            result = start;
            memset((void *)((uintptr_t)result + g_memory_offset), 0, g_heap_blocks[idx].size);
            heap_check("alloc-reuse");
            return result;
        }
    }

    /* Align the next pointer */
    result = (g_heap_next + alignment - 1) & ~(alignment - 1);

    /* Three ways this request cannot be served, and the middle one used to
     * crash rather than fail.
     *
     * `result + size > XBOX_HEAP_TOP` is the honest bound, but it is computed
     * in 32-bit unsigned arithmetic and XBOX_HEAP_TOP is the top of the RAM
     * mirror -- 1856 MB, or 0x74000000. A size near 0xFFFFFFFF makes
     * result + size WRAP to just below result, the comparison says the block
     * fits, and the memset below then zeroes four gigabytes from the top of
     * the heap. It walks off the end of the mapping and faults on the first
     * unmapped page, which is 0x74000000 exactly -- the crash reported as
     * "signal 10 (si_code 1: misaligned access), fault addr=0x374000000 in
     * __bzero", from JSRF's VirtualAlloc wrapper at sub_00145A2F while it
     * builds the level cache.
     *
     * The diagnostic for a corrupt size was already written, a dozen lines
     * below -- it just sat inside the branch the overflow skipped.
     *
     * Failing here is safe: the guest's own wrapper handles a NULL return
     * (sub_00145A51 sets the error and returns zero), which is what the
     * console would do with a request this size. The reuse path above already
     * guards its own arithmetic with `start + size < start`; this is the same
     * check the bump path was missing. */
    if (size > XBOX_HEAP_TOP - XBOX_HEAP_BASE ||
        result + size < result ||
        result + size > XBOX_HEAP_TOP) {
        fprintf(stderr, "xbox_HeapAlloc: cannot serve %u bytes (0x%08X) at "
                "0x%08X align %u -- used %u/%u%s\n",
                size, size, result, alignment, g_heap_next - XBOX_HEAP_BASE,
                (unsigned)(XBOX_HEAP_TOP - XBOX_HEAP_BASE),
                (result + size < result) ? "  [the size overflows the address"
                                           " space: a corrupt request]" : "");
        /* A request larger than the console ever had is not an exhausted heap,
         * it is a corrupt size -- and then the block histogram below answers a
         * question nobody asked. What is wanted is who asked for it, so scan
         * the caller's stack for code addresses and name the callers. */
        if (size > (XBOX_HEAP_TOP - XBOX_HEAP_BASE)) {
            const uint32_t *sp = (const uint32_t *)((uint8_t *)g_xbox_mem_offset
                                                    + g_esp);
            int i, shown = 0;
            fprintf(stderr, "  request exceeds the whole heap: corrupt size."
                            " Guest callers:\n");
            for (i = 0; i < 400 && shown < 24; i++)
                if (sp[i] > 0x11000 && sp[i] < 0x1C4000) {
                    fprintf(stderr, "    [esp+%03X] %08X\n", i * 4, sp[i]);
                    shown++;
                }
            fflush(stderr);
        }
        /* Who ate the heap? Group live blocks by size -- an exhausted heap is
         * nearly always one request size repeated, and the count names it. */
        {
            static int dumped = 0;
            static struct { uint32_t size; int n; } hist[256];
            if (!dumped) {
                int used = 0;
                dumped = 1;
                for (int i = 0; i < g_heap_block_count; i++) {
                    int j = 0;
                    if (g_heap_blocks[i].free || !g_heap_blocks[i].size) continue;
                    while (j < used && hist[j].size != g_heap_blocks[i].size) j++;
                    if (j == used) {
                        if (used == 256) continue;   /* ponytail: 256 distinct sizes is plenty */
                        hist[used].size = g_heap_blocks[i].size;
                        hist[used++].n = 0;
                    }
                    hist[j].n++;
                }
                for (int j = 0; j < used; j++) {
                    if ((uint64_t)hist[j].n * hist[j].size < 1024 * 1024) continue;
                    fprintf(stderr, "  [HEAP] %d live blocks of %u bytes (%u KB)\n",
                            hist[j].n, hist[j].size,
                            (unsigned)((uint64_t)hist[j].n * hist[j].size / 1024));
                }
                fflush(stderr);
            }
        }
        return 0;
    }

    g_heap_next = result + size;

    /* Zero-fill the allocated block (Xbox memory is always zeroed) */
    memset((void *)((uintptr_t)result + g_memory_offset), 0, size);

    if (g_heap_block_count < XBOX_HEAP_MAX_BLOCKS) {
        g_heap_blocks[g_heap_block_count].addr = result;
        g_heap_blocks[g_heap_block_count].size = size;
        g_heap_blocks[g_heap_block_count].free = 0;
        g_heap_block_count++;
    }

    g_heap_alloc_count++;
    /* Rate-limited: a debug title makes thousands of these and the log is a
     * diagnostic, not a transaction record. */
    if (g_heap_alloc_count <= 32 || (g_heap_alloc_count % 512) == 0) {
        fprintf(stderr, "  [HEAP] #%d: size=%u align=%u → 0x%08X..0x%08X (used %u/%u)\n",
                g_heap_alloc_count, size, alignment, result, result + size,
                g_heap_next - XBOX_HEAP_BASE,
                (unsigned)(XBOX_HEAP_TOP - XBOX_HEAP_BASE));
        fflush(stderr);
    }

    return result;
}

/* How big is the block at this guest address?
 *
 * MmQueryAllocationSize and ExQueryPoolBlockSize both ask this, and both used
 * to answer 0 -- ExQueryPoolBlockSize by returning a literal, and
 * MmQueryAllocationSize by having no bridge at all. The host cannot answer it:
 * VirtualQuery on the translated address reports the size of the whole 64 MB
 * guest mapping, which is a worse answer than none. The block table already
 * has the real one, and it is the same table xbox_HeapFree matches against.
 *
 * Interior addresses count: a title that asks about a pointer it has walked
 * forward is asking about the block that contains it. Returns 0 for an address
 * this heap never handed out, which is what "not one of mine" has to look like.
 */
uint32_t xbox_HeapBlockSize(uint32_t xbox_va)
{
    int i;

    if (!xbox_va)
        return 0;
    for (i = 0; i < g_heap_block_count; i++) {
        if (g_heap_blocks[i].free)
            continue;
        if (xbox_va >= g_heap_blocks[i].addr &&
            xbox_va <  g_heap_blocks[i].addr + g_heap_blocks[i].size)
            return g_heap_blocks[i].size - (xbox_va - g_heap_blocks[i].addr);
    }
    return 0;
}

void xbox_HeapFree(uint32_t xbox_va)
{
    static int frees = 0, matched = 0;

    if (!xbox_va) {
        return;
    }
    heap_check("free-entry");
    frees++;
    if (frees <= 8) {
        fprintf(stderr, "  [HEAP] free #%d va=0x%08X blocks=%d\n",
                frees, xbox_va, g_heap_block_count);
        fflush(stderr);
    }
    for (int i = 0; i < g_heap_block_count; i++) {
        if (g_heap_blocks[i].addr != xbox_va || g_heap_blocks[i].free) {
            continue;
        }
        g_heap_blocks[i].free = 1;
        if (++matched % 512 == 0) {
            fprintf(stderr, "  [HEAP] frees=%d matched=%d blocks=%d\n",
                    frees, matched, g_heap_block_count);
            fflush(stderr);
        }

        /* Coalesce with neighbours. Blocks are kept in address order, so
         * adjacency is an end==start test on the next/previous entry. Merged
         * entries are removed from the table (not zeroed in place -- a zeroed
         * entry between two free blocks used to stop them ever merging). */
        if (i + 1 < g_heap_block_count && g_heap_blocks[i + 1].free &&
            g_heap_blocks[i].addr + g_heap_blocks[i].size == g_heap_blocks[i + 1].addr) {
            g_heap_blocks[i].size += g_heap_blocks[i + 1].size;
            memmove(&g_heap_blocks[i + 1], &g_heap_blocks[i + 2],
                    (size_t)(g_heap_block_count - i - 2) * sizeof g_heap_blocks[0]);
            g_heap_block_count--;
        }
        if (i > 0 && g_heap_blocks[i - 1].free &&
            g_heap_blocks[i - 1].addr + g_heap_blocks[i - 1].size == g_heap_blocks[i].addr) {
            g_heap_blocks[i - 1].size += g_heap_blocks[i].size;
            memmove(&g_heap_blocks[i], &g_heap_blocks[i + 1],
                    (size_t)(g_heap_block_count - i - 1) * sizeof g_heap_blocks[0]);
            g_heap_block_count--;
            i--;
        }
        /* A free block at the very top of the bump region gives its space
         * back to the bump pointer, so big requests can come from there. */
        if (i == g_heap_block_count - 1 &&
            g_heap_blocks[i].addr + g_heap_blocks[i].size == g_heap_next) {
            g_heap_next = g_heap_blocks[i].addr;
            g_heap_block_count--;
        }
        return;
    }
}

HANDLE xbox_GetMappingHandle(void)
{
    return g_mapping_handle;
}
