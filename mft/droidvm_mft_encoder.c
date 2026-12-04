/* Asynchronous H.264 and HEVC encoder MFTs over the vmedia ABI.
 *
 * The transform owns one VM encoder session. ProcessInput copies an NV12 sample
 * into bounded encoder queue slots; a worker obtains coded packets and raises
 * METransformHaveOutput. ProcessOutput copies coded bytes and the echoed 100-ns
 * timestamp to the caller's sample. Drain waits for STOP/LAST and delivered
 * output; Flush rebuilds the token-owned session after joining its worker.
 * ForceKeyframe is not enabled until the production backend is verified.
 */
#include "droidvm_mft.h"
#include <vmedia_client.h>

#include <icodecapi.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* The four properties from 05-参考文档/作者方案-视频硬件编解码.md section 6.
 * Spelled out instead of using CODECAPI_* so the object does not depend on
 * which GUID library the mingw build happens to link. */
static const GUID k_codec_mean_bitrate = {
    0xf7222374, 0x2144, 0x4815,
    { 0xb5, 0x50, 0xa3, 0x7f, 0x8e, 0x12, 0xee, 0x52 }
};
static const GUID k_codec_rate_control_mode = {
    0x1c0608e9, 0x370c, 0x4710,
    { 0x8a, 0x58, 0xcb, 0x61, 0x81, 0xc4, 0x24, 0x23 }
};
static const GUID k_codec_gop_size = {
    0x95f31b26, 0x95a4, 0x41aa,
    { 0x93, 0x03, 0x24, 0x6a, 0x7f, 0xc6, 0xee, 0xf1 }
};
static const GUID k_codec_mark_ltr = {
    0xe42f4748, 0xa06d, 0x4ef9, {0x8c,0xea,0x3d,0x05,0xfd,0xe3,0xbd,0x3b}
};
static const GUID k_codec_max_refs = {
    0x964829ed, 0x94f9, 0x43b4, { 0xb7,0x4d,0xef,0x40,0x94,0x4b,0x69,0xa0 }
};
static const GUID k_codec_quality = {
    0xfcbf57a3, 0x7ea5, 0x4b0c,
    { 0x96, 0x44, 0x69, 0xb4, 0x0c, 0x39, 0xc3, 0x91 }
};
static const GUID k_codec_force_keyframe = {
    0x398c1b98, 0x8353, 0x475a,
    { 0x9e, 0xf2, 0x8f, 0x26, 0x5d, 0x26, 0x03, 0x45 }
};
static const GUID k_iid_icodecapi = {
    0x901db4c7, 0x31ce, 0x41a2,
    { 0x85, 0xdc, 0x8f, 0xa0, 0xbf, 0x41, 0xb8, 0xda }
};

#define DVM_PACK2(hi, lo) ((((UINT64)(hi)) << 32) | ((UINT64)(lo)))
#define DVM_HI32(v)       ((UINT32)(((UINT64)(v)) >> 32))
#define DVM_LO32(v)       ((UINT32)((UINT64)(v)))
#define DVM_MAX_DIM       4096u
#define DVM_MIN_ENC_DIM   128u
#define DVM_MAX_INFLIGHT  4u
#define DVM_PACKET_CAP    (4u * 1024u * 1024u)
/* Poll under io_lock, then wait outside it: a blocking GET_PACKET can starve
 * ProcessInput on Windows critical sections, which do not guarantee fairness. */
#define DVM_PACKET_TIMEOUT_MS 0u
/* Most packets are small: poll with this capacity and retry with
 * DVM_PACKET_CAP only when the driver reports ERROR_INSUFFICIENT_BUFFER (the
 * packet stays queued).  GET_PACKET is METHOD_BUFFERED, so every poll makes
 * the I/O manager allocate a system buffer of the full output size. */
#define DVM_PACKET_POLL_CAP (256u * 1024u)
/* Poll interval while a frame is in flight.  Waits go through a
 * high-resolution timer: a plain 1-2 ms timeout sleeps a whole 15.6 ms
 * scheduler tick at the default timer resolution. */
/* With a driver notify event the timer is only the fallback for a missed
 * interrupt (or a device on the polling path). */
#ifndef DVM_NOTIFY_FALLBACK_100NS
#define DVM_NOTIFY_FALLBACK_100NS (-20000LL)
#endif
#ifndef DVM_POLL_INTERVAL_100NS
#define DVM_POLL_INTERVAL_100NS (-10000LL)
#endif

typedef struct DvmPacket {
    struct DvmPacket *next;
    uint32_t size;
    uint32_t flags;
    LONGLONG time;
    LONGLONG duration;
    uint8_t data[1];
} DvmPacket;

typedef struct DvmInputTime {
    uint64_t tag;
    LONGLONG pts;
    LONGLONG duration;
    int used;
    LONGLONG queued_qpc; /* PROF: when the frame reached the host queue */
} DvmInputTime;

/* PROF: per-stage timing, logged every 100 packets when DROIDVM_MFT_LOG is set. */
typedef struct DvmProf {
    LONGLONG copy, queue, wait, poll_time, acquire, lockwait;
    uint32_t frames, packets, polls;
} DvmProf;

static LONGLONG prof_now(void)
{
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

static double prof_ms(LONGLONG ticks, uint32_t n)
{
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    return n ? (double)ticks * 1000.0 / (double)f.QuadPart / n : 0.0;
}

typedef struct DvmEncoder {
    /* COM: three interface vtable pointers; IMFTransform first so the object
     * pointer is an IMFTransform pointer without fix-up. */
    const IMFTransformVtbl           *lpVtbl;
    const IMFMediaEventGeneratorVtbl *lpEventVtbl;
    const ICodecAPIVtbl              *lpCodecVtbl;
    LONG                              ref;

    /* Lock order: api_lock -> io_lock -> lock. The packet worker never takes
     * api_lock; stop joins it without holding io_lock or the state lock. */
    CRITICAL_SECTION                  api_lock;
    CRITICAL_SECTION                  io_lock;
    CRITICAL_SECTION                  lock;
    IMFMediaEventQueue               *events;
    IMFAttributes                    *attributes;
    IMFMediaType                     *in_type;
    IMFMediaType                     *out_type;
    VM_SESSION                        *session;
    VM_ENCODER_CONFIG                 encoder_config;
    HANDLE                            worker;
    HANDLE                            wake_event;
    HANDLE                            notify_event;  /* set by the driver on device interrupts */
    int                               notify_ok;  /* the open session has notify_event registered */
    int                               worker_stop;
    int                               worker_started;
    int                               drain_done;
    int                               drain_requested;
    int                               drain_complete_posted;
    uint32_t                          active_outputs;
    uint32_t                          inflight;
    uint32_t                          next_buffer_id;
    uint64_t                          next_time_tag;
    DvmInputTime                      input_times[DVM_MAX_INFLIGHT];
    uint32_t                          packet_count;
    DvmPacket                        *packet_head;
    DvmPacket                        *packet_tail;

    uint32_t                          width;
    uint32_t                          height;
    UINT64                            frame_rate;

    int                               streaming;
    int                               draining;
    int                               need_input_posted;
    int                               fatal;
    int                               mf_started;
    int                               d3d_manager_seen;
    int                               discard_logged;

    UINT64                            frames_in;
    UINT64                            frames_out;
    UINT32                            mean_bitrate;
    UINT32                            rate_control_mode;
    UINT32                            quality;
    ULONGLONG                         input_tick;
    UINT32                            max_refs;
    UINT32                            pending_ltr; /* slot + 1, zero when idle */
    UINT32                            gop_size;
    UINT32                            force_keyframe;
    UINT32                            set_value_count;
    DvmProf                           prof;
    uint8_t                          *in_buf;      /* VM_ENCODER_INPUT + NV12, reused per frame */
    uint32_t                          in_buf_size;
    /* ENCODER IN-PLACE: the session's input slots mapped here (in_map_state 1),
     * so a frame is copied once, straight into the pool the host reads; -1 =
     * the driver has no such mapping, every frame goes through in_buf.  A slot
     * reserved for a frame that then could not be copied is kept for the next. */
    VM_ENCODER_INPUT_MAP              in_map;
    int                               in_map_state;
    int                               reserved_valid;
    uint32_t                          reserved_slot;
    uint32_t                          reserved_id;
} DvmEncoder;

#define DVM_ENC_FROM_EVENT(p) \
    ((DvmEncoder *)(void *)((uint8_t *)(p) - offsetof(DvmEncoder, lpEventVtbl)))
#define DVM_ENC_FROM_CODEC(p) \
    ((DvmEncoder *)(void *)((uint8_t *)(p) - offsetof(DvmEncoder, lpCodecVtbl)))

/* ------------------------------------------------------------------------- */
/* Helpers                                                                    */
/* ------------------------------------------------------------------------- */

static const GUID k_nalu_length_set =
    {0xa7911d53,0x12a4,0x4965,{0xae,0x70,0x6e,0xad,0xd6,0xff,0x05,0x51}};
static const GUID k_nalu_lengths =
    {0x19124e7c,0xad4b,0x465f,{0xbb,0x18,0x20,0x18,0x62,0x87,0xb6,0xaf}};

/* Each length includes the Annex B prefix, so their sum covers the sample. */
static HRESULT set_hevc_nalu_lengths(IMFSample *sample, const BYTE *data, DWORD size)
{
    DWORD local[32], *lengths = local;
    DWORD count = 0, capacity = 32, start = 0;
    unsigned zeros = 0;
    HRESULT hr = MF_E_INVALID_STREAM_DATA;
    for (DWORD i = 0; i < size; ++i) {
        if (data[i] == 0) {
            ++zeros;
            continue;
        }
        if (data[i] == 1 && zeros >= 2) {
            DWORD next = i - (zeros >= 3 ? 3 : 2);
            if (count == capacity) {
                DWORD *larger = HeapAlloc(GetProcessHeap(), 0, 2 * capacity * sizeof(*larger));
                if (!larger) { hr = E_OUTOFMEMORY; goto done; }
                memcpy(larger, lengths, count * sizeof(*lengths));
                if (lengths != local) HeapFree(GetProcessHeap(), 0, lengths);
                lengths = larger;
                capacity *= 2;
            }
            if (count) {
                lengths[count - 1] = next - start;
                start = next;
            }
            ++count;
        }
        zeros = 0;
    }
    if (count) {
        lengths[count - 1] = size - start;
        hr = IMFSample_SetBlob(sample, &k_nalu_lengths, (const BYTE *)lengths,
                               count * sizeof(*lengths));
        if (SUCCEEDED(hr))
            hr = IMFSample_SetUINT32(sample, &k_nalu_length_set, 1);
    }
done:
    if (lengths != local) HeapFree(GetProcessHeap(), 0, lengths);
    return hr;
}

static int prefer_output_event(const DvmEncoder *m)
{
    return m->max_refs > 1 ||
           (DVM_MFT_CODEC == VM_OPEN_CODEC_HEVC && m->rate_control_mode == 3u);
}

static void post_event(DvmEncoder *m, MediaEventType type, HRESULT hr)
{
    if (m->events && type == METransformNeedInput) {
        IMFMediaEvent *event = NULL;
        if (SUCCEEDED(MFCreateMediaEvent(type, &GUID_NULL, hr, NULL, &event))) {
            if (SUCCEEDED(IMFMediaEvent_SetUINT32(event, &MF_EVENT_MFT_INPUT_STREAM_ID, 0)))
                IMFMediaEventQueue_QueueEvent(m->events, event);
            IMFMediaEvent_Release(event);
        }
    } else if (m->events != NULL)
        IMFMediaEventQueue_QueueEventParamVar(m->events, type, &GUID_NULL, hr,
                                              NULL);
}

static int async_unlocked(DvmEncoder *m)
{
    UINT32 v = 0;

    if (m->attributes == NULL)
        return 0;
    if (FAILED(IMFAttributes_GetUINT32(m->attributes, &MF_TRANSFORM_ASYNC_UNLOCK,
                                       &v)))
        return 0;
    return v != 0;
}

static HRESULT copy_media_type(IMFMediaType **dst, IMFMediaType *src)
{
    IMFMediaType *copy = NULL;
    HRESULT hr;

    hr = MFCreateMediaType(&copy);
    if (FAILED(hr))
        return hr;
    hr = IMFAttributes_CopyAllItems((IMFAttributes *)src, (IMFAttributes *)copy);
    if (FAILED(hr)) {
        IMFMediaType_Release(copy);
        return hr;
    }
    if (*dst != NULL)
        IMFMediaType_Release(*dst);
    *dst = copy;
    return S_OK;
}

static int types_ready(DvmEncoder *m)
{
    return m->in_type != NULL && m->out_type != NULL;
}

static void free_packets(DvmEncoder *m)
{
    DvmPacket *p = m->packet_head;
    while (p != NULL) {
        DvmPacket *next = p->next;
        HeapFree(GetProcessHeap(), 0, p);
        p = next;
    }
    m->packet_head = m->packet_tail = NULL;
    m->packet_count = 0;
}

static HRESULT hr_from_vm_error(void)
{
    DWORD error = vm_last_error();
    return HRESULT_FROM_WIN32(error ? error : ERROR_GEN_FAILURE);
}

/* Called under the state lock. Consuming the completion state prevents the
 * worker and ProcessOutput from publishing the same drain twice. */
static int take_drain_completion(DvmEncoder *m)
{
    if(m->fatal==S_OK&&m->drain_requested&&m->drain_done&&!m->packet_head&&m->active_outputs==0&&!m->drain_complete_posted){
        m->drain_complete_posted=1;
        return 1;
    }
    return 0;
}

static void worker_sleep(DvmEncoder *m, HANDLE timer)
{
    if (timer) {
        LARGE_INTEGER due;
        HANDLE handles[3];
        DWORD count = 2;
        due.QuadPart = m->notify_ok ? DVM_NOTIFY_FALLBACK_100NS : DVM_POLL_INTERVAL_100NS;
        if (SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE)) {
            handles[0] = m->wake_event;
            handles[1] = timer;
            if (m->notify_ok) handles[count++] = m->notify_event;
            WaitForMultipleObjects(count, handles, FALSE, 100);
            return;
        }
    }
    WaitForSingleObject(m->wake_event, 2);
}

static DWORD WINAPI encoder_worker(void *arg)
{
    DvmEncoder *m = (DvmEncoder *)arg;
    const uint32_t header = (uint32_t)sizeof(VM_ENCODER_PACKET_INFO);
    uint8_t *packet_buf = (uint8_t *)HeapAlloc(GetProcessHeap(), 0, header + DVM_PACKET_CAP);
    HANDLE timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                          TIMER_ALL_ACCESS);
    if (packet_buf == NULL) {
        EnterCriticalSection(&m->lock);
        m->fatal = E_OUTOFMEMORY;
        LeaveCriticalSection(&m->lock);
        post_event(m, MEError, E_OUTOFMEMORY);
        if (timer) CloseHandle(timer);
        return 0;
    }
    for (;;) {
        VM_SESSION *session;
        int stop, can_read, post;
        EnterCriticalSection(&m->lock);
        stop = m->worker_stop;
        session = m->session;
        can_read = (m->inflight != 0 || (m->drain_requested&&!m->drain_done)) &&
                   m->packet_count < DVM_MAX_INFLIGHT;
        LeaveCriticalSection(&m->lock);
        if (stop) break;
        if (!session || !can_read) {
            WaitForSingleObject(m->wake_event, 100);
            continue;
        }
        {
            VM_ENCODER_PACKET_INFO info;
            uint8_t *bytes = packet_buf + header;
            int ok;
            DWORD error;
            LONGLONG poll_start=prof_now();
            EnterCriticalSection(&m->io_lock);
            ok=vm_encoder_get_packet_inplace(session,packet_buf,DVM_PACKET_POLL_CAP,DVM_PACKET_TIMEOUT_MS);
            error=ok?0:vm_last_error();
            if(!ok&&error==ERROR_INSUFFICIENT_BUFFER){
                ok=vm_encoder_get_packet_inplace(session,packet_buf,DVM_PACKET_CAP,DVM_PACKET_TIMEOUT_MS);
                error=ok?0:vm_last_error();
            }
            LeaveCriticalSection(&m->io_lock);
            if(ok)memcpy(&info,packet_buf,sizeof(info));
            EnterCriticalSection(&m->lock);
            m->prof.polls++;m->prof.poll_time+=prof_now()-poll_start;
            LeaveCriticalSection(&m->lock);
            if (!ok) {
                
                if (error == ERROR_SEM_TIMEOUT || error == ERROR_TIMEOUT) {
                    /* Prefer HaveOutput for reference-controlled encoding. A
                     * buffering codec still gets another input after 250 ms. */
                    EnterCriticalSection(&m->lock);
                    post = prefer_output_event(m) && m->streaming && !m->draining &&
                           !m->worker_stop && !m->need_input_posted && m->inflight &&
                           m->inflight + m->packet_count < DVM_MAX_INFLIGHT &&
                           GetTickCount64() - m->input_tick >= 250;
                    if (post) m->need_input_posted = 1;
                    LeaveCriticalSection(&m->lock);
                    if (post) post_event(m, METransformNeedInput, S_OK);
                    worker_sleep(m, timer);
                    continue;
                }
                EnterCriticalSection(&m->lock);
                m->fatal = HRESULT_FROM_WIN32(error ? error : ERROR_GEN_FAILURE);
                LeaveCriticalSection(&m->lock);
                post_event(m, MEError, m->fatal);
                break;
            }
            if ((info.Flags & VM_ENCODER_PACKET_FLAG_DRAIN_DONE) && info.BytesUsed==0) {
                int complete;
                EnterCriticalSection(&m->lock);
                if(m->inflight!=0){
                    m->fatal=MF_E_INVALID_STREAM_DATA;LeaveCriticalSection(&m->lock);
                    post_event(m,MEError,MF_E_INVALID_STREAM_DATA);break;
                }
                m->drain_done=1;
                complete=take_drain_completion(m);
                LeaveCriticalSection(&m->lock);
                
                if(complete)post_event(m,METransformDrainComplete,S_OK);
                continue;
            }
            if (info.BytesUsed != 0) {
                DvmPacket *node = (DvmPacket *)HeapAlloc(GetProcessHeap(), 0,
                                                          sizeof(*node) + info.BytesUsed);
                if (node == NULL) {
                    
                    EnterCriticalSection(&m->lock);
                    m->fatal = E_OUTOFMEMORY;
                    LeaveCriticalSection(&m->lock);
                    post_event(m, MEError, E_OUTOFMEMORY);
                    break;
                }
                node->next = NULL;
                node->size = info.BytesUsed;
                node->flags = info.Flags;
                memcpy(node->data, bytes, info.BytesUsed);
                EnterCriticalSection(&m->lock);
                {unsigned i;for(i=0;i<DVM_MAX_INFLIGHT;++i)if(m->input_times[i].used&&m->input_times[i].tag==info.Timestamp)break;
                 if(i==DVM_MAX_INFLIGHT){
                    m->fatal=MF_E_INVALID_STREAM_DATA;LeaveCriticalSection(&m->lock);
                    HeapFree(GetProcessHeap(),0,node);
                    post_event(m,MEError,MF_E_INVALID_STREAM_DATA);break;
                 }
                 node->time=m->input_times[i].pts;node->duration=m->input_times[i].duration;
                 m->input_times[i].used=0;
                 if(m->input_times[i].queued_qpc){
                    DvmProf *pf=&m->prof;
                    pf->wait+=prof_now()-m->input_times[i].queued_qpc;
                    if(++pf->packets%100u==0u){
                        dvm_logf("PROF %u packets: copy %.2f ms (acquire %.2f, io_lock wait %.2f) queue %.2f ms queued->packet %.2f ms polls/packet %.1f poll %.3f ms",
                                 pf->packets,prof_ms(pf->copy,pf->frames),prof_ms(pf->acquire,pf->frames),prof_ms(pf->lockwait,pf->frames),prof_ms(pf->queue,pf->frames),
                                 prof_ms(pf->wait,pf->packets),pf->packets?(double)pf->polls/pf->packets:0.0,
                                 prof_ms(pf->poll_time,pf->polls));
                    }
                 }
                }
                if (m->packet_tail) m->packet_tail->next = node;
                else m->packet_head = node;
                m->packet_tail = node;
                ++m->packet_count;
                if (m->inflight) --m->inflight;
                m->frames_out++;
                if(info.Flags&VM_ENCODER_PACKET_FLAG_DRAIN_DONE){
                    if(m->inflight!=0)m->fatal=MF_E_INVALID_STREAM_DATA;
                    else m->drain_done=1;
                }
                stop = m->worker_stop;
                error=m->fatal;
                /* Claim the input request before HaveOutput becomes visible.
                 * Otherwise the client can consume this output, take the
                 * NeedInput posted by ProcessOutput and submit its input
                 * before this check runs; a second NeedInput then arrives
                 * for the same request and RDP fails the graphics pipeline. */
                post = !stop && SUCCEEDED((HRESULT)error) && m->streaming &&
                       !m->draining && !m->need_input_posted &&
                       m->inflight + m->packet_count < DVM_MAX_INFLIGHT;
                if (post) m->need_input_posted = 1;
                LeaveCriticalSection(&m->lock);
                
                post_event(m, METransformHaveOutput, S_OK);
                if(FAILED((HRESULT)error)){post_event(m,MEError,(HRESULT)error);break;}
                if (post) post_event(m, METransformNeedInput, S_OK);
            } else {
                
            }
        }
    }
    HeapFree(GetProcessHeap(), 0, packet_buf);
    if (timer) CloseHandle(timer);
    return 0;
}

static void encoder_stop(DvmEncoder *m)
{
    HANDLE worker;
    VM_SESSION *session;
    EnterCriticalSection(&m->lock);
    m->worker_stop = 1;
    worker = m->worker;
    session = m->session;
    if (m->wake_event) SetEvent(m->wake_event);
    LeaveCriticalSection(&m->lock);
    if (worker) {
        WaitForSingleObject(worker, INFINITE);
        CloseHandle(worker);
    }
    if (session) vm_close(session);
    EnterCriticalSection(&m->lock);
    m->worker = NULL;
    m->session = NULL;
    m->worker_started = 0;
    m->inflight = 0;
    memset(m->input_times,0,sizeof(m->input_times));
    m->worker_stop = 0;
    free_packets(m);
    LeaveCriticalSection(&m->lock);
}

static uint32_t encoder_colorimetry(IMFMediaType *input)
{
    UINT32 matrix = 0, primaries = 0, nominal_range = 0, function = 0;
    uint32_t colorspace, quantization = 0, transfer = 0;

    IMFMediaType_GetUINT32(input, &MF_MT_YUV_MATRIX, &matrix);
    IMFMediaType_GetUINT32(input, &MF_MT_VIDEO_PRIMARIES, &primaries);
    IMFMediaType_GetUINT32(input, &MF_MT_VIDEO_NOMINAL_RANGE, &nominal_range);
    IMFMediaType_GetUINT32(input, &MF_MT_TRANSFER_FUNCTION, &function);

    /* MediaCodec signals standard as a single primaries/matrix pair.
     * Prefer the input matrix, with BT.601 as the untagged NV12 default. */
    if (matrix == MFVideoTransferMatrix_BT709 ||
        (matrix == 0 && primaries == MFVideoPrimaries_BT709)) {
        colorspace = 3; /* V4L2_COLORSPACE_REC709 */
    } else if (matrix == MFVideoTransferMatrix_BT2020_10 ||
               matrix == MFVideoTransferMatrix_BT2020_12 ||
               (matrix == 0 && primaries == MFVideoPrimaries_BT2020)) {
        colorspace = 10; /* V4L2_COLORSPACE_BT2020 */
    } else if (primaries == MFVideoPrimaries_BT470_2_SysBG) {
        colorspace = 6; /* V4L2_COLORSPACE_470_SYSTEM_BG */
    } else if (primaries == MFVideoPrimaries_BT470_2_SysM) {
        colorspace = 5; /* V4L2_COLORSPACE_470_SYSTEM_M */
    } else {
        colorspace = 1; /* V4L2_COLORSPACE_SMPTE170M */
    }
    if (nominal_range == MFNominalRange_0_255)
        quantization = 1; /* V4L2_QUANTIZATION_FULL_RANGE */
    else if (nominal_range == MFNominalRange_16_235)
        quantization = 2; /* V4L2_QUANTIZATION_LIM_RANGE */

    if (function == MFVideoTransFunc_709)
        transfer = 1; /* V4L2_XFER_FUNC_709 */
    else if (function == MFVideoTransFunc_10)
        transfer = 5; /* V4L2_XFER_FUNC_NONE (linear) */
    else if (function == MFVideoTransFunc_2084)
        transfer = 7; /* V4L2_XFER_FUNC_SMPTE2084 */

    return colorspace | (quantization << 8) | (transfer << 16);
}

static HRESULT encoder_start(DvmEncoder *m)
{
    VM_OPEN_OUT opened;
    VM_ENCODER_CONFIG cfg;
    VM_SESSION *session;
    UINT64 frame_rate;
    uint32_t width, height, bitrate, gop, colorimetry;
    DWORD tid = 0;
    EnterCriticalSection(&m->lock);
    if (m->session != NULL) { LeaveCriticalSection(&m->lock); return S_OK; }
    if (!types_ready(m)) { LeaveCriticalSection(&m->lock); return MF_E_TRANSFORM_TYPE_NOT_SET; }
    width=m->width; height=m->height; frame_rate=m->frame_rate;
    bitrate=m->mean_bitrate; gop=m->gop_size;
    colorimetry = encoder_colorimetry(m->in_type);
    LeaveCriticalSection(&m->lock);
    memset(&opened, 0, sizeof(opened));
    session=vm_open_codec(1, DVM_MFT_CODEC, &opened);
    if (!session) {HRESULT hr=hr_from_vm_error();dvm_logf("encoder OPEN failed: %08lX",(unsigned long)hr);return hr;}
    if(opened.DriverVersion < DVM_MFT_MIN_DRIVER){
        dvm_logf("%s requires driver %08X; got %08X", DVM_MFT_MODENAME,
                 DVM_MFT_MIN_DRIVER, opened.DriverVersion);
        vm_close(session);return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
    }
    memset(&cfg,0,sizeof(cfg));
    cfg.Version=VM_ENCODER_ABI_VERSION; cfg.Size=sizeof(cfg); cfg.SessionToken=opened.SessionToken;
    cfg.Width=width; cfg.Height=height; cfg.YStride=width; cfg.UVStride=width;
    /* Chroma after the luma rows rounded up to 32, as msm_vidc lays out its
     * own NV12 frames: the host then encodes our input slots in place instead
     * of copying every frame (2560x1260 -> 1280 rows). */
    cfg.UVOffset=width*(opened.DriverVersion>=VMEDIA_ENCODER_PAD_MIN_DRIVER_VERSION?(height+31u)&~31u:height);
    cfg.FrameRateNum=frame_rate ? DVM_HI32(frame_rate) : 30;
    cfg.FrameRateDen=frame_rate ? DVM_LO32(frame_rate) : 1; cfg.Bitrate=bitrate; cfg.GopFrames=gop;
    cfg.Flags=m->rate_control_mode==0u?VM_ENCODER_CONFIG_CBR:0u;
    if (m->rate_control_mode == 3u) {
        /* Match the Microsoft H.264 encoder MFT, which the RDP server falls
         * back to: at the same AVEncCommonQuality its frames are as large as
         * ours at QP ~15 (quality 100), ~17 (90), ~20 (70), ~22 (50).  The
         * old linear 0..51 mapping gave QP 0 for the quality 100 RDP asks
         * for: 2.7x larger frames and 3x slower hardware encoding. */
        UINT32 qp = 15u + ((100u - m->quality) * 3u + 10u) / 20u;
        cfg.Flags = (qp + 1u) << VM_ENCODER_CONFIG_QP_SHIFT;
    }
    cfg.Flags |= (m->max_refs - 1u) << VM_ENCODER_CONFIG_LTR_SHIFT;
    if (opened.DriverVersion >= 0x00010028u)
        cfg.Colorimetry = colorimetry;
    if (!vm_encoder_configure(session,&cfg)) { HRESULT hr=hr_from_vm_error();dvm_logf("encoder CONFIG failed: %ux%u hr=%08lX",width,height,(unsigned long)hr); vm_close(session); return hr; }
    if (!m->wake_event) m->wake_event=CreateEventW(NULL,FALSE,FALSE,NULL);
    if (!m->wake_event) { vm_close(session); return HRESULT_FROM_WIN32(GetLastError()); }
    if (!m->notify_event) m->notify_event=CreateEventW(NULL,FALSE,FALSE,NULL);
    m->notify_ok=0;
    if (m->notify_event && opened.DriverVersion >= VMEDIA_ENCODER_NOTIFY_MIN_DRIVER_VERSION) {
        ResetEvent(m->notify_event);
        m->notify_ok=vm_encoder_set_notify(session,m->notify_event);
        if(!m->notify_ok)dvm_logf("encoder notify unavailable (error %lu): polling",(unsigned long)vm_last_error());
    }
    m->reserved_valid=0;
    if (vm_encoder_map_inputs(session,&m->in_map)) {
        m->in_map_state=1;
        dvm_logf("encoder input in place: %u slot(s) of %u bytes mapped",m->in_map.Count,m->in_map.BufferLen);
    } else {
        m->in_map_state=-1;
        dvm_logf("encoder input in place unavailable (error %lu): frames go through the driver",(unsigned long)GetLastError());
    }
    EnterCriticalSection(&m->lock);
    m->session=session; m->encoder_config=cfg; m->worker_stop=0; m->drain_done=0;m->drain_requested=0;m->drain_complete_posted=0;m->active_outputs=0;
    m->worker=CreateThread(NULL,0,encoder_worker,m,0,&tid);
    if (!m->worker) {
        m->session=NULL; LeaveCriticalSection(&m->lock); vm_close(session);
        return HRESULT_FROM_WIN32(GetLastError());
    }
    m->worker_started=1;
    LeaveCriticalSection(&m->lock);
    dvm_logf("encoder opened: %ux%u stride=%u uv=%u driver=%08X notify=%d",width,height,cfg.YStride,cfg.UVOffset,opened.DriverVersion,m->notify_ok);
    return S_OK;
}

static int valid_dimensions(uint32_t w, uint32_t h)
{
    return w >= DVM_MIN_ENC_DIM && h >= DVM_MIN_ENC_DIM && w <= DVM_MAX_DIM && h <= DVM_MAX_DIM &&
           (w & 1u) == 0 && (h & 1u) == 0;
}

static void log_property(DvmEncoder *m, const char *name, UINT32 value)
{
    UINT32 n;

    EnterCriticalSection(&m->lock);
    n = ++m->set_value_count;
    LeaveCriticalSection(&m->lock);
    if (n <= 16 || (n % 60) == 0)
        dvm_logf("ICodecAPI::SetValue(%s)=%lu (#%lu, encoded frames=%llu; "
                 "host encoder client path", name, (unsigned long)value,
                 (unsigned long)n, (unsigned long long)m->frames_in);
}

/* ------------------------------------------------------------------------- */
/* IMFTransform - stream description                                          */
/* ------------------------------------------------------------------------- */

static HRESULT STDMETHODCALLTYPE enc_GetStreamLimits(IMFTransform *This,
                                                     DWORD *in_min, DWORD *in_max,
                                                     DWORD *out_min, DWORD *out_max)
{
    (void)This;
    if (in_min == NULL || in_max == NULL || out_min == NULL || out_max == NULL)
        return E_POINTER;
    *in_min = 1;
    *in_max = 1;
    *out_min = 1;
    *out_max = 1;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE enc_GetStreamCount(IMFTransform *This,
                                                    DWORD *inputs, DWORD *outputs)
{
    (void)This;
    if (inputs == NULL || outputs == NULL)
        return E_POINTER;
    *inputs = 1;
    *outputs = 1;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE enc_GetStreamIDs(IMFTransform *This, DWORD in_size,
                                                  DWORD *in_ids, DWORD out_size,
                                                  DWORD *out_ids)
{
    (void)This;
    (void)in_size;
    (void)in_ids;
    (void)out_size;
    (void)out_ids;
    return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE enc_GetInputStreamInfo(IMFTransform *This, DWORD id,
                                                        MFT_INPUT_STREAM_INFO *info)
{
    DvmEncoder *m = (DvmEncoder *)This;
    uint32_t w, h;

    if (id != 0)
        return MF_E_INVALIDSTREAMNUMBER;
    if (info == NULL)
        return E_POINTER;
    EnterCriticalSection(&m->lock);
    w = m->width;
    h = m->height;
    LeaveCriticalSection(&m->lock);

    memset(info, 0, sizeof(*info));
    info->dwFlags = MFT_INPUT_STREAM_WHOLE_SAMPLES |
                    MFT_INPUT_STREAM_SINGLE_SAMPLE_PER_BUFFER;
    info->cbSize = (w != 0 && h != 0) ? w * h * 3u / 2u : 0;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE enc_GetOutputStreamInfo(IMFTransform *This, DWORD id,
                                                         MFT_OUTPUT_STREAM_INFO *info)
{
    (void)This;
    if (id != 0)
        return MF_E_INVALIDSTREAMNUMBER;
    if (info == NULL)
        return E_POINTER;

    memset(info, 0, sizeof(*info));
    /* Each compressed access unit can use a buffer sized to that packet. */
    info->dwFlags = MFT_OUTPUT_STREAM_WHOLE_SAMPLES |
                    MFT_OUTPUT_STREAM_SINGLE_SAMPLE_PER_BUFFER |
                    MFT_OUTPUT_STREAM_PROVIDES_SAMPLES;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE enc_GetAttributes(IMFTransform *This,
                                                   IMFAttributes **attributes)
{
    DvmEncoder *m = (DvmEncoder *)This;

    if (attributes == NULL)
        return E_POINTER;
    *attributes = NULL;
    if (m->attributes == NULL)
        return E_UNEXPECTED;
    *attributes = m->attributes;
    IMFAttributes_AddRef(m->attributes);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE enc_GetInputStreamAttributes(IMFTransform *This,
                                                              DWORD id,
                                                              IMFAttributes **attributes)
{
    (void)This;
    (void)id;
    (void)attributes;
    return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE enc_GetOutputStreamAttributes(IMFTransform *This,
                                                               DWORD id,
                                                               IMFAttributes **attributes)
{
    (void)This;
    (void)id;
    (void)attributes;
    return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE enc_DeleteInputStream(IMFTransform *This, DWORD id)
{
    (void)This;
    (void)id;
    return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE enc_AddInputStreams(IMFTransform *This, DWORD streams,
                                                     DWORD *ids)
{
    (void)This;
    (void)streams;
    (void)ids;
    return E_NOTIMPL;
}

/* ------------------------------------------------------------------------- */
/* IMFTransform - media types                                                 */
/* ------------------------------------------------------------------------- */

static HRESULT STDMETHODCALLTYPE enc_GetInputAvailableType(IMFTransform *This,
                                                           DWORD id, DWORD index,
                                                           IMFMediaType **type)
{
    DvmEncoder *m = (DvmEncoder *)This;
    IMFMediaType *mt = NULL;
    HRESULT hr;
    uint32_t w, h;

    if (id != 0)
        return MF_E_INVALIDSTREAMNUMBER;
    if (type == NULL)
        return E_POINTER;
    *type = NULL;
    if (index != 0)
        return MF_E_NO_MORE_TYPES;

    hr = MFCreateMediaType(&mt);
    if (FAILED(hr))
        return hr;
    hr = IMFMediaType_SetGUID(mt, &MF_MT_MAJOR_TYPE, &MFMediaType_Video);
    if (SUCCEEDED(hr))
        hr = IMFMediaType_SetGUID(mt, &MF_MT_SUBTYPE, &MFVideoFormat_NV12);
    EnterCriticalSection(&m->lock);
    w = m->width;
    h = m->height;
    LeaveCriticalSection(&m->lock);
    if (SUCCEEDED(hr) && w != 0 && h != 0) {
        hr = IMFMediaType_SetUINT64(mt, &MF_MT_FRAME_SIZE, DVM_PACK2(w, h));
        if (SUCCEEDED(hr))
            hr = IMFMediaType_SetUINT32(mt, &MF_MT_DEFAULT_STRIDE, w);
        if (SUCCEEDED(hr))
            hr = IMFMediaType_SetUINT32(mt, &MF_MT_INTERLACE_MODE,
                                        (UINT32)MFVideoInterlace_Progressive);
    }
    if (FAILED(hr)) {
        IMFMediaType_Release(mt);
        return hr;
    }
    *type = mt;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE enc_GetOutputAvailableType(IMFTransform *This,
                                                            DWORD id, DWORD index,
                                                            IMFMediaType **type)
{
    DvmEncoder *m = (DvmEncoder *)This;
    IMFMediaType *mt = NULL;
    HRESULT hr;
    uint32_t w, h;
    UINT64 fps;

    if (id != 0)
        return MF_E_INVALIDSTREAMNUMBER;
    if (type == NULL)
        return E_POINTER;
    *type = NULL;
    if (index != 0)
        return MF_E_NO_MORE_TYPES;

    EnterCriticalSection(&m->lock);
    w = m->width ? m->width : 1920u;
    h = m->height ? m->height : 1080u;
    fps = m->frame_rate;
    LeaveCriticalSection(&m->lock);

    hr = MFCreateMediaType(&mt);
    if (FAILED(hr))
        return hr;
    hr = IMFMediaType_SetGUID(mt, &MF_MT_MAJOR_TYPE, &MFMediaType_Video);
    if (SUCCEEDED(hr))
        hr = IMFMediaType_SetGUID(mt, &MF_MT_SUBTYPE, &DVM_MFT_CODED_SUBTYPE);
    if (SUCCEEDED(hr))
        hr = IMFMediaType_SetUINT64(mt, &MF_MT_FRAME_SIZE, DVM_PACK2(w, h));
    if (SUCCEEDED(hr))
        hr = IMFMediaType_SetUINT64(mt, &MF_MT_FRAME_RATE,
                                    fps ? fps : DVM_PACK2(30, 1));
    if (SUCCEEDED(hr))
        hr = IMFMediaType_SetUINT64(mt, &MF_MT_PIXEL_ASPECT_RATIO,
                                    DVM_PACK2(1, 1));
    if (SUCCEEDED(hr))
        hr = IMFMediaType_SetUINT32(mt, &MF_MT_INTERLACE_MODE,
                                    (UINT32)MFVideoInterlace_Progressive);
    if (SUCCEEDED(hr))
        hr = IMFMediaType_SetUINT32(mt, &MF_MT_AVG_BITRATE,
                                    m->mean_bitrate ? m->mean_bitrate : 8000000u);
    if (SUCCEEDED(hr))
        hr = IMFMediaType_SetUINT32(mt, &MF_MT_ALL_SAMPLES_INDEPENDENT, 0);
    if (FAILED(hr)) {
        IMFMediaType_Release(mt);
        return hr;
    }
    *type = mt;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE enc_SetInputType_impl(IMFTransform *This, DWORD id,
                                                  IMFMediaType *type, DWORD flags)
{
    DvmEncoder *m = (DvmEncoder *)This;
    GUID major = {0}, subtype = {0};
    UINT64 frame_size = 0;
    HRESULT hr;
    uint32_t w = 0, h = 0;
    int post = 0;

    if (id != 0)
        return MF_E_INVALIDSTREAMNUMBER;
    if (!async_unlocked(m))
        return MF_E_TRANSFORM_ASYNC_LOCKED;
    if (type == NULL) {
        EnterCriticalSection(&m->lock);
        if (m->in_type != NULL) {
            IMFMediaType_Release(m->in_type);
            m->in_type = NULL;
        }
        m->width = 0;
        m->height = 0;
        LeaveCriticalSection(&m->lock);
        return S_OK;
    }

    hr = IMFMediaType_GetGUID(type, &MF_MT_MAJOR_TYPE, &major);
    if (FAILED(hr) || !IsEqualGUID(&major, &MFMediaType_Video))
        return MF_E_INVALIDMEDIATYPE;
    hr = IMFMediaType_GetGUID(type, &MF_MT_SUBTYPE, &subtype);
    if (FAILED(hr) || !IsEqualGUID(&subtype, &MFVideoFormat_NV12))
        return MF_E_INVALIDMEDIATYPE;

    if (SUCCEEDED(IMFMediaType_GetUINT64(type, &MF_MT_FRAME_SIZE, &frame_size)) &&
        frame_size != 0) {
        w = DVM_HI32(frame_size);
        h = DVM_LO32(frame_size);
        if (!valid_dimensions(w, h))
            return MF_E_INVALIDMEDIATYPE;
        EnterCriticalSection(&m->lock);
        if (m->session) { LeaveCriticalSection(&m->lock); return MF_E_TRANSFORM_CANNOT_CHANGE_MEDIATYPE_WHILE_PROCESSING; }
        if (m->out_type != NULL) {
            UINT64 out_size = 0;
            if (SUCCEEDED(IMFMediaType_GetUINT64(m->out_type, &MF_MT_FRAME_SIZE, &out_size)) &&
                out_size != 0 && (DVM_HI32(out_size) != w || DVM_LO32(out_size) != h)) {
                LeaveCriticalSection(&m->lock); return MF_E_INVALIDMEDIATYPE;
            }
        }
        LeaveCriticalSection(&m->lock);
    }
    if (flags & MFT_SET_TYPE_TEST_ONLY)
        return S_OK;

    hr = copy_media_type(&m->in_type, type);
    if (FAILED(hr))
        return hr;

    EnterCriticalSection(&m->lock);
    if (w != 0 && h != 0) {
        m->width = w;
        m->height = h;
    }
    post = m->streaming && !m->need_input_posted && types_ready(m);
    if (post)
        m->need_input_posted = 1;
    LeaveCriticalSection(&m->lock);

    if (post)
        post_event(m, METransformNeedInput, S_OK);
    dvm_logf("encoder SetInputType: NV12 %ux%u", w, h);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE enc_SetOutputType_impl(IMFTransform *This, DWORD id,
                                                   IMFMediaType *type, DWORD flags)
{
    DvmEncoder *m = (DvmEncoder *)This;
    GUID major = {0}, subtype = {0};
    UINT64 frame_size = 0;
    HRESULT hr;
    uint32_t w = 0, h = 0;
    int post = 0;

    if (id != 0)
        return MF_E_INVALIDSTREAMNUMBER;
    if (!async_unlocked(m))
        return MF_E_TRANSFORM_ASYNC_LOCKED;
    if (type == NULL) {
        EnterCriticalSection(&m->lock);
        if (m->out_type != NULL) {
            IMFMediaType_Release(m->out_type);
            m->out_type = NULL;
        }
        LeaveCriticalSection(&m->lock);
        return S_OK;
    }

    hr = IMFMediaType_GetGUID(type, &MF_MT_MAJOR_TYPE, &major);
    if (FAILED(hr) || !IsEqualGUID(&major, &MFMediaType_Video))
        return MF_E_INVALIDMEDIATYPE;
    hr = IMFMediaType_GetGUID(type, &MF_MT_SUBTYPE, &subtype);
    if (FAILED(hr) || !IsEqualGUID(&subtype, &DVM_MFT_CODED_SUBTYPE))
        return MF_E_INVALIDMEDIATYPE;

    if (SUCCEEDED(IMFMediaType_GetUINT64(type, &MF_MT_FRAME_SIZE, &frame_size)) &&
        frame_size != 0) {
        w = DVM_HI32(frame_size);
        h = DVM_LO32(frame_size);
        if (!valid_dimensions(w, h))
            return MF_E_INVALIDMEDIATYPE;
        EnterCriticalSection(&m->lock);
        if (m->session) { LeaveCriticalSection(&m->lock); return MF_E_TRANSFORM_CANNOT_CHANGE_MEDIATYPE_WHILE_PROCESSING; }
        if (m->in_type != NULL) {
            UINT64 in_size = 0;
            if (SUCCEEDED(IMFMediaType_GetUINT64(m->in_type, &MF_MT_FRAME_SIZE, &in_size)) &&
                in_size != 0 && (DVM_HI32(in_size) != w || DVM_LO32(in_size) != h)) {
                LeaveCriticalSection(&m->lock); return MF_E_INVALIDMEDIATYPE;
            }
        }
        LeaveCriticalSection(&m->lock);
    }
    if (flags & MFT_SET_TYPE_TEST_ONLY)
        return S_OK;

    hr = copy_media_type(&m->out_type, type);
    if (FAILED(hr))
        return hr;
    if (DVM_MFT_CODEC == VM_OPEN_CODEC_HEVC) {
        hr = IMFMediaType_SetUINT32(m->out_type, &k_nalu_length_set, 1);
        if (FAILED(hr)) return hr;
    }
    EnterCriticalSection(&m->lock);
    if (w != 0 && h != 0) {
        m->width = w;
        m->height = h;
    }
    {UINT32 bitrate=0;
     if(SUCCEEDED(IMFMediaType_GetUINT32(type,&MF_MT_AVG_BITRATE,&bitrate))&&bitrate)m->mean_bitrate=bitrate;}
    if (SUCCEEDED(IMFMediaType_GetUINT64(type, &MF_MT_FRAME_RATE,
                                         &m->frame_rate)) &&
        m->frame_rate == 0) {
        m->frame_rate = DVM_PACK2(30, 1);
    }
    post = m->streaming && !m->need_input_posted && types_ready(m);
    if (post)
        m->need_input_posted = 1;
    LeaveCriticalSection(&m->lock);

    if (post)
        post_event(m, METransformNeedInput, S_OK);
    dvm_logf("%s SetOutputType: %ux%u", DVM_MFT_MODENAME, w, h);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE enc_GetInputCurrentType(IMFTransform *This, DWORD id,
                                                         IMFMediaType **type)
{
    DvmEncoder *m = (DvmEncoder *)This;

    if (id != 0)
        return MF_E_INVALIDSTREAMNUMBER;
    if (type == NULL)
        return E_POINTER;
    *type = NULL;
    if (m->in_type == NULL)
        return MF_E_TRANSFORM_TYPE_NOT_SET;
    *type = m->in_type;
    IMFMediaType_AddRef(m->in_type);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE enc_GetOutputCurrentType(IMFTransform *This, DWORD id,
                                                          IMFMediaType **type)
{
    DvmEncoder *m = (DvmEncoder *)This;

    if (id != 0)
        return MF_E_INVALIDSTREAMNUMBER;
    if (type == NULL)
        return E_POINTER;
    *type = NULL;
    if (m->out_type == NULL)
        return MF_E_TRANSFORM_TYPE_NOT_SET;
    *type = m->out_type;
    IMFMediaType_AddRef(m->out_type);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE enc_GetInputStatus(IMFTransform *This, DWORD id,
                                                    DWORD *flags)
{
    DvmEncoder *m = (DvmEncoder *)This;
    int accept = 0;

    if (id != 0)
        return MF_E_INVALIDSTREAMNUMBER;
    if (flags == NULL)
        return E_POINTER;
    EnterCriticalSection(&m->lock);
    accept = m->streaming && !m->draining && types_ready(m) &&
             m->inflight + m->packet_count < DVM_MAX_INFLIGHT && m->fatal == S_OK;
    LeaveCriticalSection(&m->lock);
    *flags = accept ? MFT_INPUT_STATUS_ACCEPT_DATA : 0;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE enc_GetOutputStatus(IMFTransform *This,
                                                     DWORD *flags)
{
    DvmEncoder *m = (DvmEncoder *)This;
    if (flags == NULL) return E_POINTER;
    EnterCriticalSection(&m->lock);
    *flags = m->packet_head ? MFT_OUTPUT_STATUS_SAMPLE_READY : 0;
    LeaveCriticalSection(&m->lock);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE enc_SetOutputBounds(IMFTransform *This,
                                                     LONGLONG lower,
                                                     LONGLONG upper)
{
    (void)This;
    (void)lower;
    (void)upper;
    return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE enc_ProcessEvent(IMFTransform *This, DWORD id,
                                                  IMFMediaEvent *event)
{
    (void)This;
    (void)id;
    (void)event;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE enc_ProcessMessage_impl(IMFTransform *This,
                                                    MFT_MESSAGE_TYPE message,
                                                    ULONG_PTR param)
{
    DvmEncoder *m = (DvmEncoder *)This;
    HRESULT hr;
    int post = 0;
    (void)param;
    switch (message) {
    case MFT_MESSAGE_NOTIFY_BEGIN_STREAMING:
        return encoder_start(m);
    case MFT_MESSAGE_NOTIFY_START_OF_STREAM:
        hr = encoder_start(m);
        if (FAILED(hr))
            return hr;
        EnterCriticalSection(&m->lock);
        m->streaming = 1;
        m->draining = 0;
        post = !m->need_input_posted && m->inflight + m->packet_count < DVM_MAX_INFLIGHT;
        if (post)
            m->need_input_posted = 1;
        LeaveCriticalSection(&m->lock);
        if (post)
            post_event(m, METransformNeedInput, S_OK);
        return S_OK;
    case MFT_MESSAGE_NOTIFY_END_STREAMING:
        EnterCriticalSection(&m->lock); m->pending_ltr=0;m->streaming=0; m->need_input_posted=0; LeaveCriticalSection(&m->lock);
        encoder_stop(m);
        return S_OK;
    case MFT_MESSAGE_COMMAND_FLUSH:
        {
            IMFMediaEvent *event=NULL;
            EnterCriticalSection(&m->lock);
            m->pending_ltr=0;m->streaming=0;m->need_input_posted=0;
            LeaveCriticalSection(&m->lock);
            /* api_lock excludes every public input/output/lifecycle operation.
             * Joining the worker before discarding output is the epoch barrier. */
            encoder_stop(m);
            while(SUCCEEDED(IMFMediaEventQueue_GetEvent(m->events,MF_EVENT_FLAG_NO_WAIT,&event))){
                IMFMediaEvent_Release(event);event=NULL;
            }
            EnterCriticalSection(&m->lock);
            m->draining=0;m->drain_requested=0;m->drain_done=0;
            m->drain_complete_posted=0;m->active_outputs=0;m->fatal=S_OK;
            LeaveCriticalSection(&m->lock);
            return S_OK;
        }
    case MFT_MESSAGE_COMMAND_DRAIN:
        if(!m->session)return MF_E_TRANSFORM_TYPE_NOT_SET;
        EnterCriticalSection(&m->lock);
        if(m->drain_requested){LeaveCriticalSection(&m->lock);return S_OK;}
        LeaveCriticalSection(&m->lock);
        /* The API lock excludes input/stop. Hold io_lock until the successful
         * control has been published, so the worker cannot outrun this state. */
        EnterCriticalSection(&m->io_lock);
        if(!vm_encoder_control(m->session,VM_IOCTL_ENC_DRAIN)){
            hr=hr_from_vm_error();LeaveCriticalSection(&m->io_lock);return hr;
        }
        EnterCriticalSection(&m->lock);
        m->draining=1;m->drain_requested=1;m->drain_done=0;
        m->drain_complete_posted=0;m->need_input_posted=0;
        LeaveCriticalSection(&m->lock);
        LeaveCriticalSection(&m->io_lock);
        SetEvent(m->wake_event);
        return S_OK;
    case MFT_MESSAGE_NOTIFY_END_OF_STREAM:
        EnterCriticalSection(&m->lock); m->draining=1; m->need_input_posted=0; LeaveCriticalSection(&m->lock);
        return S_OK;
    case MFT_MESSAGE_SET_D3D_MANAGER:
        EnterCriticalSection(&m->lock); m->d3d_manager_seen=1; LeaveCriticalSection(&m->lock); return S_OK;
    default:
        return S_OK;
    }
}

/* A 2D NV12 surface can have a zero IMFMediaBuffer current length. Its
 * contiguous representation has tightly packed rows regardless of pitch. */
/* Luma rows past the visible ones, up to the chroma: the last visible row
 * repeated (cheapest for the encoder to code; the stream crops them away). */
static void pad_luma_rows(BYTE *dst, DWORD w, DWORD h, DWORD rows)
{
    for (DWORD row = h; row < rows; ++row)
        memcpy(dst + (size_t)row * w, dst + (size_t)(h - 1) * w, w);
}

static HRESULT copy_nv12_input(IMFMediaBuffer *buffer, BYTE *dst, DWORD total,
                               DWORD w, DWORD h, DWORD src_stride,
                               DWORD y_stride, DWORD uv_stride, DWORD uv_offset)
{
    IMF2DBuffer *surface = NULL;
    BYTE *src = NULL;
    DWORD length = 0;
    HRESULT hr;

    if (SUCCEEDED(IMFMediaBuffer_QueryInterface(buffer, &IID_IMF2DBuffer,
                                                (void **)&surface))) {
        hr = IMF2DBuffer_GetContiguousLength(surface, &length);
        if (SUCCEEDED(hr) && length != (uint64_t)w * (h + h / 2))
            hr = MF_E_INVALIDMEDIATYPE;
        if (SUCCEEDED(hr) && y_stride == w && uv_stride == w && uv_offset >= w * h) {
            /* Packed rows: straight in, then the chroma moved down past the
             * padded luma rows (no intermediate copy of the frame). */
            hr = IMF2DBuffer_ContiguousCopyTo(surface, dst, w * h + w * (h / 2));
            IMF2DBuffer_Release(surface);
            if (SUCCEEDED(hr) && uv_offset != w * h) {
                memmove(dst + uv_offset, dst + (size_t)w * h, (size_t)w * (h / 2));
                pad_luma_rows(dst, w, h, uv_offset / w);
            }
            return hr;
        }
        if (SUCCEEDED(hr)) {
            src = HeapAlloc(GetProcessHeap(), 0, length);
            hr = src ? IMF2DBuffer_ContiguousCopyTo(surface, src, length) : E_OUTOFMEMORY;
        }
        IMF2DBuffer_Release(surface);
        if (FAILED(hr)) {
            if (src) HeapFree(GetProcessHeap(), 0, src);
            return hr;
        }
        src_stride = w;
    } else {
        DWORD capacity = 0;
        hr = IMFMediaBuffer_Lock(buffer, &src, &capacity, &length);
        if (FAILED(hr)) return hr;
        /* After a session reconnect the RDP server can hand over a full-size
         * frame with CurrentLength 0 (seen at 1280x720 and 2560x1264).
         * Rejecting it makes the server fall back to the software encoder,
         * which reads the buffer anyway, so trust the capacity. */
        if (length < (uint64_t)src_stride * (h + h / 2) &&
            capacity >= (uint64_t)src_stride * (h + h / 2)) {
            static LONG logged;
            if (!InterlockedExchange(&logged, 1))
                dvm_logf("NV12 buffer length=%lu below frame size, using capacity=%lu stride=%lu height=%lu",length,capacity,src_stride,h);
            length = capacity;
        }
        if (length < (uint64_t)src_stride * (h + h / 2)) {
            dvm_logf("short NV12 buffer length=%lu capacity=%lu stride=%lu height=%lu",length,capacity,src_stride,h);
            IMFMediaBuffer_Unlock(buffer);
            return MF_E_BUFFERTOOSMALL;
        }
    }

    /* Padding only exists when the host layout is wider/taller than the frame;
     * rows of padding alone (packed strides) are filled after the copy. */
    if (y_stride != w || uv_stride != w || total != uv_offset + uv_stride * (h / 2)) {
        memset(dst, 16, uv_offset);
        memset(dst + uv_offset, 128, total - uv_offset);
    }
    if (src_stride == w && y_stride == w && uv_stride == w && uv_offset == w * h) {
        memcpy(dst, src, (size_t)w * h);
        memcpy(dst + uv_offset, src + (size_t)h * src_stride, (size_t)w * (h / 2));
    } else if (src_stride == w && y_stride == w && uv_stride == w && uv_offset > w * h) {
        memcpy(dst, src, (size_t)w * h);
        memcpy(dst + uv_offset, src + (size_t)h * src_stride, (size_t)w * (h / 2));
        pad_luma_rows(dst, w, h, uv_offset / w);
    } else {
    for (DWORD row = 0; row < h; ++row)
        memcpy(dst + (size_t)row * y_stride, src + (size_t)row * src_stride, w);
    const BYTE *chroma = src + (size_t)h * src_stride;
    for (DWORD row = 0; row < h / 2; ++row)
        memcpy(dst + uv_offset + (size_t)row * uv_stride, chroma + (size_t)row * src_stride, w);
    }
    if (surface) HeapFree(GetProcessHeap(), 0, src);
    else IMFMediaBuffer_Unlock(buffer);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE enc_ProcessInput_impl(IMFTransform *This, DWORD id,
                                                  IMFSample *sample, DWORD flags)
{
    DvmEncoder *m=(DvmEncoder *)This;
    IMFMediaBuffer *buffer=NULL;
    uint8_t *nv12=NULL;
    int in_place=0;
    uint32_t w,h,src_stride,y_stride,uv_stride,uv_offset,total,buffer_id;
    uint64_t tag=0;
    LONGLONG sample_time=0,sample_duration=0;
    unsigned timing_slot=DVM_MAX_INFLIGHT;
    VM_ENCODER_INPUT in;
    HRESULT hr;
    int post=0;
    (void)flags;
    if(id!=0)return MF_E_INVALIDSTREAMNUMBER;
    if(!sample)return E_POINTER;
    if(!async_unlocked(m))return MF_E_TRANSFORM_ASYNC_LOCKED;
    hr=IMFSample_GetSampleTime(sample,&sample_time);
    if(FAILED(hr))return hr;
    hr=IMFSample_GetSampleDuration(sample,&sample_duration);
    if(hr==MF_E_NO_SAMPLE_DURATION){
        UINT32 num=DVM_HI32(m->frame_rate),den=DVM_LO32(m->frame_rate);
        if(!num||!den){num=30;den=1;}
        sample_duration=(LONGLONG)((10000000ull*den)/num);
    }else if(FAILED(hr))return hr;
    if(sample_duration<=0)return E_INVALIDARG;
    EnterCriticalSection(&m->lock);
    if(m->fatal!=S_OK){hr=m->fatal;LeaveCriticalSection(&m->lock);return hr;}
    if(!types_ready(m)||!m->session){LeaveCriticalSection(&m->lock);return MF_E_TRANSFORM_TYPE_NOT_SET;}
    if(!m->streaming||m->draining||m->inflight+m->packet_count>=DVM_MAX_INFLIGHT){LeaveCriticalSection(&m->lock);return MF_E_NOTACCEPTING;}
    w=m->width;h=m->height;y_stride=m->encoder_config.YStride;uv_stride=m->encoder_config.UVStride;uv_offset=m->encoder_config.UVOffset;
    buffer_id=m->next_buffer_id++;++m->inflight;m->need_input_posted=0;
    LeaveCriticalSection(&m->lock);
    if(w==0||h==0||y_stride<w||uv_stride<w||uv_offset<y_stride*h){hr=MF_E_INVALIDMEDIATYPE;goto fail_slot;}
    src_stride=w;
    { LONG mf_stride=0; if(SUCCEEDED(IMFMediaType_GetUINT32(m->in_type,&MF_MT_DEFAULT_STRIDE,(UINT32 *)&mf_stride))&&mf_stride>0)src_stride=(uint32_t)mf_stride; }
    if(src_stride<w){hr=MF_E_INVALIDMEDIATYPE;goto fail_slot;}
    if((uint64_t)uv_offset+(uint64_t)uv_stride*(h/2u)>UINT32_MAX){hr=MF_E_INVALIDMEDIATYPE;goto fail_slot;}
    total=uv_offset+uv_stride*(h/2u);
    LONGLONG t_copy=prof_now();
    if(FAILED(IMFSample_ConvertToContiguousBuffer(sample,&buffer))) {hr=E_FAIL;goto fail_slot;}
    /* One reusable buffer: VM_ENCODER_INPUT header + NV12 payload, sent as is
     * (no per-frame 5 MB allocations, no second copy behind the header).
     * Only the input path touches it; the client serialises ProcessInput. */
    /* In place: a slot of the pool reserved for this frame, written through our
     * mapping; otherwise (no mapping, or no free slot yet) the driver copies. */
    nv12=NULL;in_place=0;
    if(m->in_map_state==1&&total<=m->in_map.BufferLen){
        uint32_t slot=0;int ok=1;
        if(m->reserved_valid){slot=m->reserved_slot;buffer_id=m->reserved_id;}
        else{
            LONGLONG t_a0=prof_now(),t_a1;
            EnterCriticalSection(&m->io_lock);
            t_a1=prof_now();
            ok=vm_encoder_acquire_input(m->session,buffer_id,&slot);
            LeaveCriticalSection(&m->io_lock);
            m->prof.lockwait+=t_a1-t_a0;m->prof.acquire+=prof_now()-t_a1;
        }
        if(ok&&slot<m->in_map.Count&&m->in_map.Va[slot]){
            nv12=(BYTE *)(uintptr_t)m->in_map.Va[slot];in_place=1;
            m->reserved_valid=1;m->reserved_slot=slot;m->reserved_id=buffer_id;
        }
    }
    if(!in_place){
        if(m->in_buf_size<sizeof(VM_ENCODER_INPUT)+total){
            if(m->in_buf)HeapFree(GetProcessHeap(),0,m->in_buf);
            m->in_buf=(uint8_t *)HeapAlloc(GetProcessHeap(),0,sizeof(VM_ENCODER_INPUT)+total);
            m->in_buf_size=m->in_buf?(uint32_t)(sizeof(VM_ENCODER_INPUT)+total):0u;
        }
        nv12=m->in_buf?m->in_buf+sizeof(VM_ENCODER_INPUT):NULL;
    }
    hr=nv12 ? copy_nv12_input(buffer,nv12,total,w,h,src_stride,y_stride,uv_stride,uv_offset) : E_OUTOFMEMORY;
    IMFMediaBuffer_Release(buffer);
    if (FAILED(hr)) {
        if (hr == MF_E_BUFFERTOOSMALL) {
            /* No frame reached the host. Leave the outstanding input request
             * available so the caller can retry with a complete sample. */
            EnterCriticalSection(&m->lock);
            --m->inflight;
            m->need_input_posted = 1;
            LeaveCriticalSection(&m->lock);
            return hr;
        }
        goto fail_slot;
    }
    /* Host tags are also MediaCodec presentation times: advance by duration,
     * not 1us per frame. Keep 100ns accumulated duration to avoid NTSC drift;
     * each transmitted tag is unique and microsecond aligned. Original signed
     * PTS/duration remain in the bounded table (including duplicate user PTS). */
    EnterCriticalSection(&m->lock);
    for(unsigned i=0;i<DVM_MAX_INFLIGHT;++i)if(!m->input_times[i].used){timing_slot=i;break;}
    {uint64_t step=(uint64_t)sample_duration<10u?10u:(uint64_t)sample_duration;
     if(m->next_time_tag==0)m->next_time_tag=10u;
     if(timing_slot<DVM_MAX_INFLIGHT && step<=(uint64_t)INT64_MAX-m->next_time_tag){
        tag=(m->next_time_tag/10u)*10u;
        m->next_time_tag+=step;
        m->input_times[timing_slot]=(DvmInputTime){tag,sample_time,sample_duration,1};
     }
    }
    LeaveCriticalSection(&m->lock);
    if(!tag){hr=E_UNEXPECTED;goto fail_slot;}
    memset(&in,0,sizeof(in));in.Version=VM_ENCODER_ABI_VERSION;in.Size=sizeof(in);in.SessionToken=m->encoder_config.SessionToken;
    in.BufferId=buffer_id;in.DataSize=total;in.Timestamp=tag;
    EnterCriticalSection(&m->lock);in.Flags=m->force_keyframe?VM_ENCODER_INPUT_FORCE_KEYFRAME:0;
    in.Flags |= m->pending_ltr << VM_ENCODER_INPUT_LTR_SHIFT;
    LeaveCriticalSection(&m->lock);in.YOffset=0;in.UVOffset=uv_offset;in.YStride=y_stride;in.UVStride=uv_stride;
    LONGLONG t_queue=prof_now();
    EnterCriticalSection(&m->io_lock);
    m->prof.lockwait+=prof_now()-t_queue;
    {int ok=in_place?vm_encoder_queue_input_slot(m->session,&in):vm_encoder_queue_input_inplace(m->session,&in,m->in_buf,total);hr=ok?S_OK:hr_from_vm_error();}
    if(in_place)m->reserved_valid=0;
    LeaveCriticalSection(&m->io_lock);
    {LONGLONG t_done=prof_now();
     EnterCriticalSection(&m->lock);
     m->prof.frames++;m->prof.copy+=t_queue-t_copy;m->prof.queue+=t_done-t_queue;
     if(timing_slot<DVM_MAX_INFLIGHT&&m->input_times[timing_slot].tag==tag)m->input_times[timing_slot].queued_qpc=t_done;
     LeaveCriticalSection(&m->lock);}
    if(FAILED(hr))goto fail_slot;
    EnterCriticalSection(&m->lock);m->pending_ltr=0;if(in.Flags&VM_ENCODER_INPUT_FORCE_KEYFRAME)m->force_keyframe=0;m->frames_in++;m->input_tick=GetTickCount64();if(!prefer_output_event(m) && m->inflight+m->packet_count<DVM_MAX_INFLIGHT&&!m->need_input_posted&&!m->draining){m->need_input_posted=1;post=1;}LeaveCriticalSection(&m->lock);
    if(m->wake_event)SetEvent(m->wake_event);if(post)post_event(m,METransformNeedInput,S_OK);
    return S_OK;
fail_slot:
    EnterCriticalSection(&m->lock);
    if(timing_slot<DVM_MAX_INFLIGHT&&m->input_times[timing_slot].tag==tag)m->input_times[timing_slot].used=0;
    if(m->inflight)--m->inflight;if(m->fatal==S_OK)m->fatal=hr;
    LeaveCriticalSection(&m->lock);
    return hr;
}

static HRESULT STDMETHODCALLTYPE enc_ProcessOutput_impl(IMFTransform *This, DWORD flags,
                                                   DWORD count,
                                                   MFT_OUTPUT_DATA_BUFFER *buffers,
                                                   DWORD *status)
{
    DvmEncoder *m=(DvmEncoder *)This;
    DvmPacket *node;
    IMFSample *sample;
    IMFMediaBuffer *buffer=NULL;
    BYTE *dst=NULL;
    DWORD max_len=0,current=0;
    HRESULT hr;
    (void)flags;
    if(status)*status=0;
    if(count!=1||!buffers)return E_INVALIDARG;
    if(buffers[0].dwStreamID!=0)return MF_E_INVALIDSTREAMNUMBER;
    sample=buffers[0].pSample;
    EnterCriticalSection(&m->lock);
    node=m->packet_head;
    if(node){m->packet_head=node->next;if(!m->packet_head)m->packet_tail=NULL;if(m->packet_count)--m->packet_count;++m->active_outputs;}
    hr=m->fatal;
    LeaveCriticalSection(&m->lock);
    if(!node)return FAILED(hr)?hr:MF_E_TRANSFORM_NEED_MORE_INPUT;
    if (!sample) {
        hr = MFCreateSample(&sample);
        if (FAILED(hr)) goto requeue;
        hr = MFCreateMemoryBuffer(node->size, &buffer);
        if (FAILED(hr)) goto requeue;
        hr = IMFSample_AddBuffer(sample, buffer);
        IMFMediaBuffer_Release(buffer);
        if (FAILED(hr)) goto requeue;
    }
    hr=IMFSample_ConvertToContiguousBuffer(sample,&buffer);
    if(FAILED(hr))goto requeue;
    hr=IMFMediaBuffer_Lock(buffer,&dst,&max_len,&current);
    if(FAILED(hr)){IMFMediaBuffer_Release(buffer);goto requeue;}
    if(max_len<node->size){IMFMediaBuffer_Unlock(buffer);IMFMediaBuffer_Release(buffer);hr=MF_E_BUFFERTOOSMALL;goto requeue;}
    memcpy(dst,node->data,node->size);
    IMFMediaBuffer_Unlock(buffer);
    hr=IMFMediaBuffer_SetCurrentLength(buffer,node->size);
    IMFMediaBuffer_Release(buffer);
    if(FAILED(hr))goto requeue;
    hr=IMFSample_SetSampleTime(sample,node->time);
    if(FAILED(hr))goto requeue;
    hr=IMFSample_SetSampleDuration(sample,node->duration);
    if(FAILED(hr))goto requeue;
    if (DVM_MFT_CODEC == VM_OPEN_CODEC_HEVC) {
        hr = set_hevc_nalu_lengths(sample, node->data, node->size);
        if (FAILED(hr)) goto requeue;
    }
    dvm_logf("encoded output bytes=%u pts=%lld duration=%lld",node->size,(long long)node->time,(long long)node->duration);
    (void)IMFAttributes_SetUINT32((IMFAttributes *)sample,&MFSampleExtension_CleanPoint,
        (node->flags&VM_ENCODER_PACKET_FLAG_KEYFRAME)?1u:0u);
    buffers[0].dwStatus=0;
    buffers[0].pSample=sample;
    {
        int complete;
        HeapFree(GetProcessHeap(),0,node);
        if(m->wake_event)SetEvent(m->wake_event);
        EnterCriticalSection(&m->lock);
        --m->active_outputs;
        complete=take_drain_completion(m);
        if(m->inflight+m->packet_count<DVM_MAX_INFLIGHT&&!m->need_input_posted&&!m->draining){m->need_input_posted=1;hr=S_OK;}else hr=S_FALSE;
        LeaveCriticalSection(&m->lock);
        if(complete)post_event(m,METransformDrainComplete,S_OK);
        if(hr==S_OK)post_event(m,METransformNeedInput,S_OK);
    }
    return S_OK;
requeue:
    if (!buffers[0].pSample && sample) IMFSample_Release(sample);
    EnterCriticalSection(&m->lock);node->next=m->packet_head;m->packet_head=node;if(!m->packet_tail)m->packet_tail=node;++m->packet_count;--m->active_outputs;LeaveCriticalSection(&m->lock);
    if(m->wake_event)SetEvent(m->wake_event);
    return hr;
}

/* ------------------------------------------------------------------------- */
/* IMFMediaEventGenerator                                                     */
/* ------------------------------------------------------------------------- */

static HRESULT STDMETHODCALLTYPE enc_QueryInterface(IMFTransform *This, REFIID riid,
                                                    void **ppv);
static ULONG STDMETHODCALLTYPE enc_AddRef(IMFTransform *This);
static ULONG STDMETHODCALLTYPE enc_Release(IMFTransform *This);

static HRESULT STDMETHODCALLTYPE evt_QueryInterface(IMFMediaEventGenerator *This,
                                                    REFIID riid, void **ppv)
{
    return enc_QueryInterface((IMFTransform *)DVM_ENC_FROM_EVENT(This), riid, ppv);
}

static ULONG STDMETHODCALLTYPE evt_AddRef(IMFMediaEventGenerator *This)
{
    return enc_AddRef((IMFTransform *)DVM_ENC_FROM_EVENT(This));
}

static ULONG STDMETHODCALLTYPE evt_Release(IMFMediaEventGenerator *This)
{
    return enc_Release((IMFTransform *)DVM_ENC_FROM_EVENT(This));
}

static HRESULT STDMETHODCALLTYPE evt_GetEvent(IMFMediaEventGenerator *This,
                                              DWORD flags, IMFMediaEvent **event)
{
    DvmEncoder *m = DVM_ENC_FROM_EVENT(This);

    if (m->events == NULL)
        return MF_E_SHUTDOWN;
    return IMFMediaEventQueue_GetEvent(m->events, flags, event);
}

static HRESULT STDMETHODCALLTYPE evt_BeginGetEvent(IMFMediaEventGenerator *This,
                                                   IMFAsyncCallback *callback,
                                                   IUnknown *state)
{
    DvmEncoder *m = DVM_ENC_FROM_EVENT(This);

    if (m->events == NULL)
        return MF_E_SHUTDOWN;
    return IMFMediaEventQueue_BeginGetEvent(m->events, callback, state);
}

static HRESULT STDMETHODCALLTYPE evt_EndGetEvent(IMFMediaEventGenerator *This,
                                                 IMFAsyncResult *result,
                                                 IMFMediaEvent **event)
{
    DvmEncoder *m = DVM_ENC_FROM_EVENT(This);

    if (m->events == NULL)
        return MF_E_SHUTDOWN;
    return IMFMediaEventQueue_EndGetEvent(m->events, result, event);
}

static HRESULT STDMETHODCALLTYPE evt_QueueEvent(IMFMediaEventGenerator *This,
                                                MediaEventType type,
                                                REFGUID ext_type, HRESULT hr,
                                                const PROPVARIANT *value)
{
    DvmEncoder *m = DVM_ENC_FROM_EVENT(This);

    if (m->events == NULL)
        return MF_E_SHUTDOWN;
    return IMFMediaEventQueue_QueueEventParamVar(m->events, type, ext_type, hr,
                                                 value);
}

/* ------------------------------------------------------------------------- */
/* ICodecAPI                                                                  */
/* ------------------------------------------------------------------------- */

static int codec_api_supported(REFGUID api)
{
    return (DVM_MFT_CODEC == VM_OPEN_CODEC_H264 && (IsEqualGUID(api, &k_codec_max_refs) || IsEqualGUID(api, &k_codec_mark_ltr))) ||
           IsEqualGUID(api, &k_codec_mean_bitrate) ||
           IsEqualGUID(api, &k_codec_rate_control_mode) ||
           IsEqualGUID(api, &k_codec_quality) ||
           IsEqualGUID(api, &k_codec_gop_size) ||
           IsEqualGUID(api, &k_codec_force_keyframe);
}

static const char *codec_api_name(REFGUID api)
{
    if (IsEqualGUID(api, &k_codec_mean_bitrate))
        return "AVEncCommonMeanBitRate";
    if (IsEqualGUID(api, &k_codec_mark_ltr)) return "AVEncVideoMarkLTRFrame";
    if (IsEqualGUID(api, &k_codec_max_refs)) return "AVEncVideoMaxNumRefFrame";
    if (IsEqualGUID(api, &k_codec_rate_control_mode))
        return "AVEncCommonRateControlMode";
    if (IsEqualGUID(api, &k_codec_quality))
        return "AVEncCommonQuality";
    if (IsEqualGUID(api, &k_codec_gop_size))
        return "AVEncMPVGOPSize";
    if (IsEqualGUID(api, &k_codec_force_keyframe))
        return "AVEncVideoForceKeyFrame";
    return "unknown";
}

static HRESULT STDMETHODCALLTYPE codec_QueryInterface(ICodecAPI *This, REFIID riid,
                                                      void **ppv)
{
    return enc_QueryInterface((IMFTransform *)DVM_ENC_FROM_CODEC(This), riid, ppv);
}

static ULONG STDMETHODCALLTYPE codec_AddRef(ICodecAPI *This)
{
    return enc_AddRef((IMFTransform *)DVM_ENC_FROM_CODEC(This));
}

static ULONG STDMETHODCALLTYPE codec_Release(ICodecAPI *This)
{
    return enc_Release((IMFTransform *)DVM_ENC_FROM_CODEC(This));
}

static HRESULT STDMETHODCALLTYPE codec_IsSupported(ICodecAPI *This, const GUID *Api)
{
    (void)This;
    if (Api == NULL)
        return E_POINTER;
    return codec_api_supported(Api) ? S_OK : S_FALSE;
}

static HRESULT STDMETHODCALLTYPE codec_IsModifiable(ICodecAPI *This, const GUID *Api)
{
    DvmEncoder *m=DVM_ENC_FROM_CODEC(This);
    int modifiable;
    if (Api == NULL)return E_POINTER;
    EnterCriticalSection(&m->api_lock);
    modifiable=codec_api_supported(Api)&&(!m->session||IsEqualGUID(Api,&k_codec_mark_ltr)||IsEqualGUID(Api,&k_codec_force_keyframe)||IsEqualGUID(Api,&k_codec_mean_bitrate));
    LeaveCriticalSection(&m->api_lock);
    return modifiable?S_OK:S_FALSE;
}

static HRESULT STDMETHODCALLTYPE codec_GetParameterRange(ICodecAPI *This,
                                                         const GUID *Api,
                                                         VARIANT *ValueMin,
                                                         VARIANT *ValueMax,
                                                         VARIANT *SteppingDelta)
{
    (void)This;
    (void)Api;
    if (Api && DVM_MFT_CODEC == VM_OPEN_CODEC_H264 && IsEqualGUID(Api, &k_codec_max_refs)) {
        if (!ValueMin || !ValueMax || !SteppingDelta) return E_POINTER;
        V_VT(ValueMin) = V_VT(ValueMax) = V_VT(SteppingDelta) = VT_UI4;
        V_UI4(ValueMin) = V_UI4(SteppingDelta) = 1;
        V_UI4(ValueMax) = 3;
        return S_OK;
    }
    (void)ValueMin;
    (void)ValueMax;
    (void)SteppingDelta;
    return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE codec_GetParameterValues(ICodecAPI *This,
                                                          const GUID *Api,
                                                          VARIANT **Values,
                                                          ULONG *ValuesCount)
{
    (void)This;
    (void)Api;
    if (Values != NULL)
        *Values = NULL;
    if (ValuesCount != NULL)
        *ValuesCount = 0;
    return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE codec_GetDefaultValue(ICodecAPI *This,
                                                       const GUID *Api,
                                                       VARIANT *Value)
{
    DvmEncoder *m = DVM_ENC_FROM_CODEC(This);

    (void)m;
    if (Api == NULL || Value == NULL)
        return E_POINTER;
    if (!codec_api_supported(Api))
        return S_FALSE;
    V_VT(Value) = VT_UI4;
    if (IsEqualGUID(Api, &k_codec_mean_bitrate))
        V_UI4(Value) = 8000000u;
    else if (IsEqualGUID(Api, &k_codec_rate_control_mode))
        V_UI4(Value) = 2u;        /* eAVEncCommonRateControlMode_UnconstrainedVBR */
    else if (IsEqualGUID(Api, &k_codec_quality))
        V_UI4(Value) = 50u;
    else if (IsEqualGUID(Api, &k_codec_max_refs)) V_UI4(Value) = 1;
    else if (IsEqualGUID(Api, &k_codec_gop_size))
        V_UI4(Value) = 30u;
    else
        V_UI4(Value) = 0u;        /* force-keyframe is a one-shot command */
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE codec_GetValue(ICodecAPI *This, const GUID *Api,
                                                VARIANT *Value)
{
    DvmEncoder *m = DVM_ENC_FROM_CODEC(This);

    if (Api == NULL || Value == NULL)
        return E_POINTER;
    if (!codec_api_supported(Api))
        return S_FALSE;
    V_VT(Value) = VT_UI4;
    EnterCriticalSection(&m->lock);
    if (IsEqualGUID(Api, &k_codec_mean_bitrate))
        V_UI4(Value) = m->mean_bitrate;
    else if (IsEqualGUID(Api, &k_codec_rate_control_mode))
        V_UI4(Value) = m->rate_control_mode;
    else if (IsEqualGUID(Api, &k_codec_quality))
        V_UI4(Value) = m->quality;
    else if (IsEqualGUID(Api, &k_codec_max_refs)) V_UI4(Value) = m->max_refs;
    else if (IsEqualGUID(Api, &k_codec_mark_ltr)) V_UI4(Value) = m->pending_ltr ? m->pending_ltr - 1u : 0u;
    else if (IsEqualGUID(Api, &k_codec_gop_size))
        V_UI4(Value) = m->gop_size;
    else
        V_UI4(Value) = m->force_keyframe;
    LeaveCriticalSection(&m->lock);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE codec_SetValue(ICodecAPI *This, const GUID *Api,
                                                VARIANT *Value)
{
    DvmEncoder *m = DVM_ENC_FROM_CODEC(This);
    UINT32 v;

    if (Api == NULL || Value == NULL)
        return E_POINTER;
    if (!codec_api_supported(Api))
        return E_NOTIMPL;
    if (V_VT(Value) == VT_UI4)
        v = V_UI4(Value);
    else if (V_VT(Value) == VT_I4)
        v = (UINT32)V_I4(Value);
    else if (V_VT(Value) == VT_BOOL)
        v = (V_BOOL(Value) != VARIANT_FALSE) ? 1u : 0u;
    else
        return E_INVALIDARG;
    if(IsEqualGUID(Api,&k_codec_rate_control_mode)&&v!=0u&&v!=2u&&v!=3u)return E_NOTIMPL;
    if (IsEqualGUID(Api,&k_codec_max_refs) && (v < 1 || v > 3)) return E_INVALIDARG;
    if(IsEqualGUID(Api,&k_codec_quality)&&v>100u)return E_INVALIDARG;
    if((IsEqualGUID(Api,&k_codec_mean_bitrate)||IsEqualGUID(Api,&k_codec_gop_size))&&(!v||v>INT32_MAX))return E_INVALIDARG;
    EnterCriticalSection(&m->api_lock);
    if(m->session&&IsEqualGUID(Api,&k_codec_mean_bitrate)){
        HRESULT hr;
        EnterCriticalSection(&m->lock);
        if(m->draining){LeaveCriticalSection(&m->lock);LeaveCriticalSection(&m->api_lock);return MF_E_NOTACCEPTING;}
        LeaveCriticalSection(&m->lock);
        EnterCriticalSection(&m->io_lock);
        {int ok=vm_encoder_set_bitrate(m->session,v);hr=ok?S_OK:hr_from_vm_error();}
        LeaveCriticalSection(&m->io_lock);
        if(FAILED(hr)){LeaveCriticalSection(&m->api_lock);return hr;}
    }else if(m->session&&!IsEqualGUID(Api,&k_codec_mark_ltr)&&!IsEqualGUID(Api,&k_codec_force_keyframe)){
        LeaveCriticalSection(&m->api_lock);return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
    }
    EnterCriticalSection(&m->lock);
    if (IsEqualGUID(Api, &k_codec_mean_bitrate)) {
        m->mean_bitrate = v;
        if (m->out_type != NULL)
            (void)IMFMediaType_SetUINT32(m->out_type, &MF_MT_AVG_BITRATE, v);
    } else if (IsEqualGUID(Api, &k_codec_rate_control_mode)) {
        m->rate_control_mode = v;
    } else if (IsEqualGUID(Api, &k_codec_quality)) {
        m->quality = v;
    } else if (IsEqualGUID(Api, &k_codec_max_refs)) {
        m->max_refs = v;
        m->pending_ltr = 0;
    } else if (IsEqualGUID(Api, &k_codec_mark_ltr)) {
        if (v >= m->max_refs - 1u || m->draining) {
            LeaveCriticalSection(&m->lock);
            LeaveCriticalSection(&m->api_lock);
            return E_INVALIDARG;
        }
        m->pending_ltr = v + 1u;
    } else if (IsEqualGUID(Api, &k_codec_gop_size)) {
        m->gop_size = v;
    } else {
        m->force_keyframe = v ? 1u : 0u;
    }
    LeaveCriticalSection(&m->lock);

    log_property(m, codec_api_name(Api), v);
    LeaveCriticalSection(&m->api_lock);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE codec_RegisterForEvent(ICodecAPI *This,
                                                        const GUID *Api,
                                                        LONG_PTR userData)
{
    (void)This;
    (void)Api;
    (void)userData;
    return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE codec_UnregisterForEvent(ICodecAPI *This,
                                                          const GUID *Api)
{
    (void)This;
    (void)Api;
    return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE codec_SetAllDefaults(ICodecAPI *This)
{
    DvmEncoder *m = DVM_ENC_FROM_CODEC(This);

    EnterCriticalSection(&m->api_lock);
    if(m->session){LeaveCriticalSection(&m->api_lock);return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);}
    EnterCriticalSection(&m->lock);
    m->mean_bitrate = 8000000u;
    m->rate_control_mode = 2u;
    m->quality = 50u;
    m->max_refs = 1;
    m->pending_ltr = 0;
    m->gop_size = 30u;
    m->force_keyframe = 0u;
    LeaveCriticalSection(&m->lock);
    dvm_logf("ICodecAPI::SetAllDefaults (encoder defaults)");
    LeaveCriticalSection(&m->api_lock);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE codec_SetValueWithNotify(ICodecAPI *This,
                                                          const GUID *Api,
                                                          VARIANT *Value,
                                                          GUID **ChangedParam,
                                                          ULONG *ChangedParamCount)
{
    (void)This;
    (void)Api;
    (void)Value;
    if (ChangedParam != NULL)
        *ChangedParam = NULL;
    if (ChangedParamCount != NULL)
        *ChangedParamCount = 0;
    return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE codec_SetAllDefaultsWithNotify(ICodecAPI *This,
                                                                GUID **ChangedParam,
                                                                ULONG *ChangedParamCount)
{
    (void)This;
    if (ChangedParam != NULL)
        *ChangedParam = NULL;
    if (ChangedParamCount != NULL)
        *ChangedParamCount = 0;
    return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE codec_GetAllSettings(ICodecAPI *This, IStream *stream)
{
    (void)This;
    (void)stream;
    return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE codec_SetAllSettings(ICodecAPI *This, IStream *stream)
{
    (void)This;
    (void)stream;
    return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE codec_SetAllSettingsWithNotify(ICodecAPI *This,
                                                                IStream *stream,
                                                                GUID **ChangedParam,
                                                                ULONG *ChangedParamCount)
{
    (void)This;
    (void)stream;
    if (ChangedParam != NULL)
        *ChangedParam = NULL;
    if (ChangedParamCount != NULL)
        *ChangedParamCount = 0;
    return E_NOTIMPL;
}

/* ------------------------------------------------------------------------- */
/* IUnknown                                                                   */
/* ------------------------------------------------------------------------- */

/* Public state-changing calls are serialized independently of the worker's
 * bounded device IO. Every early return remains inside the implementation. */
static HRESULT STDMETHODCALLTYPE enc_SetInputType(IMFTransform *t,DWORD id,IMFMediaType *type,DWORD flags)
{DvmEncoder *m=(DvmEncoder *)t;HRESULT hr;EnterCriticalSection(&m->api_lock);hr=enc_SetInputType_impl(t,id,type,flags);LeaveCriticalSection(&m->api_lock);return hr;}
static HRESULT STDMETHODCALLTYPE enc_SetOutputType(IMFTransform *t,DWORD id,IMFMediaType *type,DWORD flags)
{DvmEncoder *m=(DvmEncoder *)t;HRESULT hr;EnterCriticalSection(&m->api_lock);hr=enc_SetOutputType_impl(t,id,type,flags);LeaveCriticalSection(&m->api_lock);return hr;}
static HRESULT STDMETHODCALLTYPE enc_ProcessMessage(IMFTransform *t,MFT_MESSAGE_TYPE msg,ULONG_PTR param)
{DvmEncoder *m=(DvmEncoder *)t;HRESULT hr;EnterCriticalSection(&m->api_lock);dvm_logf("ProcessMessage msg=%u",(unsigned)msg);hr=enc_ProcessMessage_impl(t,msg,param);if(FAILED(hr))dvm_logf("ProcessMessage failed hr=%08lX",(unsigned long)hr);LeaveCriticalSection(&m->api_lock);return hr;}
static HRESULT STDMETHODCALLTYPE enc_ProcessInput(IMFTransform *t,DWORD id,IMFSample *sample,DWORD flags)
{DvmEncoder *m=(DvmEncoder *)t;HRESULT hr;EnterCriticalSection(&m->api_lock);hr=enc_ProcessInput_impl(t,id,sample,flags);if(FAILED(hr))dvm_logf("ProcessInput failed hr=%08lX frames_in=%llu",(unsigned long)hr,(unsigned long long)m->frames_in);LeaveCriticalSection(&m->api_lock);return hr;}
static HRESULT STDMETHODCALLTYPE enc_ProcessOutput(IMFTransform *t,DWORD flags,DWORD count,MFT_OUTPUT_DATA_BUFFER *buffers,DWORD *status)
{DvmEncoder *m=(DvmEncoder *)t;HRESULT hr;EnterCriticalSection(&m->api_lock);hr=enc_ProcessOutput_impl(t,flags,count,buffers,status);if(FAILED(hr)&&hr!=MF_E_TRANSFORM_NEED_MORE_INPUT)dvm_logf("ProcessOutput failed hr=%08lX frames_out=%llu",(unsigned long)hr,(unsigned long long)m->frames_out);LeaveCriticalSection(&m->api_lock);return hr;}

static const IMFTransformVtbl g_transform_vtbl = {
    enc_QueryInterface,
    enc_AddRef,
    enc_Release,
    enc_GetStreamLimits,
    enc_GetStreamCount,
    enc_GetStreamIDs,
    enc_GetInputStreamInfo,
    enc_GetOutputStreamInfo,
    enc_GetAttributes,
    enc_GetInputStreamAttributes,
    enc_GetOutputStreamAttributes,
    enc_DeleteInputStream,
    enc_AddInputStreams,
    enc_GetInputAvailableType,
    enc_GetOutputAvailableType,
    enc_SetInputType,
    enc_SetOutputType,
    enc_GetInputCurrentType,
    enc_GetOutputCurrentType,
    enc_GetInputStatus,
    enc_GetOutputStatus,
    enc_SetOutputBounds,
    enc_ProcessEvent,
    enc_ProcessMessage,
    enc_ProcessInput,
    enc_ProcessOutput
};

static const IMFMediaEventGeneratorVtbl g_event_vtbl = {
    evt_QueryInterface,
    evt_AddRef,
    evt_Release,
    evt_GetEvent,
    evt_BeginGetEvent,
    evt_EndGetEvent,
    evt_QueueEvent
};

static const ICodecAPIVtbl g_codec_vtbl = {
    codec_QueryInterface,
    codec_AddRef,
    codec_Release,
    codec_IsSupported,
    codec_IsModifiable,
    codec_GetParameterRange,
    codec_GetParameterValues,
    codec_GetDefaultValue,
    codec_GetValue,
    codec_SetValue,
    codec_RegisterForEvent,
    codec_UnregisterForEvent,
    codec_SetAllDefaults,
    codec_SetValueWithNotify,
    codec_SetAllDefaultsWithNotify,
    codec_GetAllSettings,
    codec_SetAllSettings,
    codec_SetAllSettingsWithNotify
};

static HRESULT STDMETHODCALLTYPE enc_QueryInterface(IMFTransform *This, REFIID riid,
                                                    void **ppv)
{
    DvmEncoder *m = (DvmEncoder *)This;

    if (ppv == NULL)
        return E_POINTER;
    *ppv = NULL;

    if (IsEqualIID(riid, &IID_IUnknown) || IsEqualIID(riid, &IID_IMFTransform)) {
        *ppv = (void *)m;
    } else if (IsEqualIID(riid, &IID_IMFMediaEventGenerator)) {
        *ppv = (void *)&m->lpEventVtbl;
    } else if (IsEqualIID(riid, &k_iid_icodecapi)) {
        *ppv = (void *)&m->lpCodecVtbl;
    } else {
        return E_NOINTERFACE;
    }
    enc_AddRef(This);
    return S_OK;
}

static ULONG STDMETHODCALLTYPE enc_AddRef(IMFTransform *This)
{
    DvmEncoder *m = (DvmEncoder *)This;

    return (ULONG)InterlockedIncrement(&m->ref);
}

static ULONG STDMETHODCALLTYPE enc_Release(IMFTransform *This)
{
    DvmEncoder *m = (DvmEncoder *)This;
    LONG ref = InterlockedDecrement(&m->ref);

    if (ref != 0)
        return (ULONG)ref;

    encoder_stop(m);
    if (m->wake_event != NULL) {
        CloseHandle(m->wake_event);
        m->wake_event = NULL;
    }
    if (m->notify_event != NULL) {
        CloseHandle(m->notify_event);
        m->notify_event = NULL;
    }
    if (m->events != NULL) {
        IMFMediaEventQueue_Shutdown(m->events);
        IMFMediaEventQueue_Release(m->events);
        m->events = NULL;
    }
    if (m->attributes != NULL)
        IMFAttributes_Release(m->attributes);
    if (m->in_type != NULL)
        IMFMediaType_Release(m->in_type);
    if (m->out_type != NULL)
        IMFMediaType_Release(m->out_type);
    if (m->mf_started)
        MFShutdown();
    DeleteCriticalSection(&m->lock);
    DeleteCriticalSection(&m->io_lock);
    DeleteCriticalSection(&m->api_lock);
    dvm_logf("encoder destroyed: frames_in=%llu frames_out=%llu",
             (unsigned long long)m->frames_in,
             (unsigned long long)m->frames_out);
    if (m->in_buf != NULL)
        HeapFree(GetProcessHeap(), 0, m->in_buf);
    HeapFree(GetProcessHeap(), 0, m);
    dvm_mft_release_object();
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Construction                                                               */
/* ------------------------------------------------------------------------- */

HRESULT dvm_mft_create_instance(REFIID riid, void **ppv)
{
    DvmEncoder *m;
    HRESULT hr;

    if (ppv == NULL)
        return E_POINTER;
    *ppv = NULL;

    m = (DvmEncoder *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*m));
    if (m == NULL)
        return E_OUTOFMEMORY;

    m->lpVtbl = &g_transform_vtbl;
    m->lpEventVtbl = &g_event_vtbl;
    m->lpCodecVtbl = &g_codec_vtbl;
    m->ref = 1;
    m->fatal = S_OK;
    m->mean_bitrate = 8000000u;
    m->rate_control_mode = 2u;
    m->quality = 50u;
    m->max_refs = 1;
    m->pending_ltr = 0;
    m->gop_size = 30u;
    InitializeCriticalSection(&m->api_lock);
    InitializeCriticalSection(&m->io_lock);
    InitializeCriticalSection(&m->lock);

    hr = MFCreateEventQueue(&m->events);
    if (FAILED(hr)) {
        if (MFStartup(MF_VERSION, MFSTARTUP_LITE) == S_OK) {
            m->mf_started = 1;
            hr = MFCreateEventQueue(&m->events);
        }
    }
    if (FAILED(hr))
        goto fail;
    hr = MFCreateAttributes(&m->attributes, 8);
    if (FAILED(hr))
        goto fail;

    (void)IMFAttributes_SetUINT32(m->attributes, &MF_TRANSFORM_ASYNC, 1);
    (void)IMFAttributes_SetUINT32(m->attributes, &MF_TRANSFORM_ASYNC_UNLOCK, 0);
    (void)IMFAttributes_SetUINT32(m->attributes, &MFT_CODEC_MERIT_Attribute,
                                  DVM_MFT_MERIT);
    (void)IMFAttributes_SetString(m->attributes, &MFT_FRIENDLY_NAME_Attribute,
                                  DVM_MFT_FRIENDLY_NAME);
    (void)IMFAttributes_SetGUID(m->attributes, &MFT_TRANSFORM_CLSID_Attribute,
                                dvm_mft_clsid());

    dvm_mft_addref_object();
    dvm_logf("encoder MFT created (async=1, merit=0x%08X, client=encoder ABI)", DVM_MFT_MERIT);
    hr = enc_QueryInterface((IMFTransform *)m, riid, ppv);
    enc_Release((IMFTransform *)m);
    return hr;

fail:
    if (m->events != NULL) {
        IMFMediaEventQueue_Shutdown(m->events);
        IMFMediaEventQueue_Release(m->events);
    }
    if (m->attributes != NULL)
        IMFAttributes_Release(m->attributes);
    if (m->mf_started)
        MFShutdown();
    DeleteCriticalSection(&m->lock);
    DeleteCriticalSection(&m->io_lock);
    DeleteCriticalSection(&m->api_lock);
    HeapFree(GetProcessHeap(), 0, m);
    return hr;
}
