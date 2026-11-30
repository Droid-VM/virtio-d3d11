/* M2: D3D11 video DDI -> DXVK video processor bridge.
 *
 * Why this file exists: the UMD already links DXVK's D3D11 implementation and
 * creates an internal DXVK device (device.c: D3D11CreateDevice on the DXVK
 * adapter). DXVK's ID3D11VideoDevice / ID3D11VideoContext implement the whole
 * video processor, including the YUV->RGB conversion and the scaling blit
 * (thirdparty/dxvk/src/d3d11/d3d11_video.cpp + d3d11_video_blit_*.frag/vert).
 * The DDI in d3d11_video.c therefore does not reimplement any of that: it
 * translates the DDI structs into the runtime interfaces and calls them.
 *
 * The whole file is C++ only because the D3D11 runtime headers are. It does
 * not include any WDK/DDI header, so the two worlds cannot collide.
 *
 * Threading: DXVK's immediate context serialises its own command stream; the
 * DDI calls this from the runtime's D3D11 device threads, exactly like
 * resource.c already calls ID3D11Device1 / ID3D11DeviceContext1.
 *
 * Synchronisation: VideoProcessorBlt only queues work. It runs in the same
 * DXVK command stream as the app's other D3D11 commands, so no extra fence is
 * needed here; present signals device->base.pPresentFence on pCtx4, flushes and
 * waits for it (dxgi.c: virtio_wddm_sync_with_present_context), which covers
 * every earlier blit. No busy-wait is introduced by this file. */

#include <cstdint>
#include <memory>
#include <new>

#include <d3d11_1.h>
#include <dxgi.h>

#include "d3d11_video_dxvk.h"
extern "C" {
#include "vp_identity_trace.h"
}

/* VP9TRACE (2026-10-25): the UMD log.  Declared here instead of pulling in the
 * DDI headers (this file deliberately includes none): adapter.c defines it with
 * C linkage and default visibility, and both objects are linked into the same
 * dx11um DLL.  Used only by the two diagnostic probes below. */
extern "C" void virtio_wddm_log(const char *file, int line, const char *label,
                                const char *format, ...);
#define VTRACE(...) virtio_wddm_log(__FILE__, __LINE__, "INFO", __VA_ARGS__)

namespace {

constexpr UINT kMaxBlitStreams = 8;

static_assert(sizeof(D3D11_VIDEO_PROCESSOR_COLOR_SPACE) == sizeof(UINT),
              "color space is a 32-bit bitfield");
static_assert(sizeof(D3D11_VIDEO_COLOR) == 4 * sizeof(float),
              "D3D11_VIDEO_COLOR is four floats");

inline ID3D11VideoDevice *as_video_device(void *p) {
    return static_cast<ID3D11VideoDevice *>(p);
}

inline ID3D11VideoContext *as_video_context(void *p) {
    return static_cast<ID3D11VideoContext *>(p);
}

inline ID3D11VideoProcessorEnumerator *as_enum(void *p) {
    return static_cast<ID3D11VideoProcessorEnumerator *>(p);
}

inline ID3D11VideoProcessor *as_processor(void *p) {
    return static_cast<ID3D11VideoProcessor *>(p);
}

inline ID3D11VideoProcessorInputView *as_input_view(void *p) {
    return static_cast<ID3D11VideoProcessorInputView *>(p);
}

inline ID3D11VideoProcessorOutputView *as_output_view(void *p) {
    return static_cast<ID3D11VideoProcessorOutputView *>(p);
}

inline ID3D11Resource *as_resource(void *p) {
    return static_cast<ID3D11Resource *>(p);
}

inline D3D11_VIDEO_PROCESSOR_COLOR_SPACE color_space_from_bits(UINT bits) {
    D3D11_VIDEO_PROCESSOR_COLOR_SPACE value;
    memcpy(&value, &bits, sizeof(value));
    return value;
}

inline D3D11_VIDEO_COLOR color_from_floats(const float color[4]) {
    D3D11_VIDEO_COLOR value = {};
    if (color)
        memcpy(&value, color, sizeof(value));
    return value;
}

inline D3D11_VIDEO_PROCESSOR_STREAM stream_from_ddi(const VIRTIO_WDDM_VideoStream &in) {
    D3D11_VIDEO_PROCESSOR_STREAM out = {};
    out.Enable = in.enable;
    out.OutputIndex = in.output_index;
    out.InputFrameOrField = in.input_frame_or_field;
    out.PastFrames = 0;
    out.FutureFrames = 0;
    out.pInputSurface = as_input_view(in.input_view);
    return out;
}

} /* namespace */

extern "C" HRESULT virtio_wddm_dxvk_video_get(void *d3d11_device, void *d3d11_context,
                                              void **video_device, void **video_context) {
    if (!d3d11_device || !d3d11_context || !video_device || !video_context)
        return E_INVALIDARG;

    *video_device = nullptr;
    *video_context = nullptr;

    ID3D11VideoDevice *device = nullptr;
    HRESULT hr = static_cast<IUnknown *>(d3d11_device)->QueryInterface(
        __uuidof(ID3D11VideoDevice), reinterpret_cast<void **>(&device));
    if (FAILED(hr))
        return hr;

    ID3D11VideoContext *context = nullptr;
    hr = static_cast<IUnknown *>(d3d11_context)->QueryInterface(
        __uuidof(ID3D11VideoContext), reinterpret_cast<void **>(&context));
    if (FAILED(hr)) {
        device->Release();
        return hr;
    }

    *video_device = device;
    *video_context = context;
    return S_OK;
}

extern "C" void virtio_wddm_dxvk_video_release(void *video_device, void *video_context) {
    if (video_context)
        as_video_context(video_context)->Release();
    if (video_device)
        as_video_device(video_device)->Release();
}

extern "C" HRESULT virtio_wddm_dxvk_video_create_enum(
        void *video_device, const VIRTIO_WDDM_VideoContentDesc *desc, void **enumeration) {
    if (!video_device || !desc || !enumeration)
        return E_INVALIDARG;

    *enumeration = nullptr;

    D3D11_VIDEO_PROCESSOR_CONTENT_DESC content = {};
    content.InputFrameFormat = static_cast<D3D11_VIDEO_FRAME_FORMAT>(desc->frame_format);
    content.InputFrameRate.Numerator = desc->input_numerator;
    content.InputFrameRate.Denominator = desc->input_denominator;
    content.InputWidth = desc->input_width;
    content.InputHeight = desc->input_height;
    content.OutputFrameRate.Numerator = desc->output_numerator;
    content.OutputFrameRate.Denominator = desc->output_denominator;
    content.OutputWidth = desc->output_width;
    content.OutputHeight = desc->output_height;
    content.Usage = static_cast<D3D11_VIDEO_USAGE>(desc->usage);

    ID3D11VideoProcessorEnumerator *object = nullptr;
    HRESULT hr;
    try {
        hr = as_video_device(video_device)->CreateVideoProcessorEnumerator(&content, &object);
    } catch (...) {
        return E_OUTOFMEMORY;
    }
    if (SUCCEEDED(hr))
        *enumeration = object;
    return hr;
}

extern "C" void virtio_wddm_dxvk_video_destroy_enum(void *enumeration) {
    if (enumeration)
        as_enum(enumeration)->Release();
}

extern "C" HRESULT virtio_wddm_dxvk_video_create_processor(void *video_device, void *enumeration,
                                                           UINT rate_conversion_index,
                                                           void **processor) {
    if (!video_device || !enumeration || !processor)
        return E_INVALIDARG;

    *processor = nullptr;

    ID3D11VideoProcessor *object = nullptr;
    HRESULT hr;
    try {
        hr = as_video_device(video_device)->CreateVideoProcessor(
            as_enum(enumeration), rate_conversion_index, &object);
    } catch (...) {
        return E_OUTOFMEMORY;
    }
    if (SUCCEEDED(hr))
        *processor = object;
    return hr;
}

extern "C" void virtio_wddm_dxvk_video_destroy_processor(void *processor) {
    if (processor)
        as_processor(processor)->Release();
}

/* VP_IDENTITY_DIAG_BEGIN */
extern "C" ULONG_PTR virtio_wddm_dxvk_video_view_resource_identity(void *view, BOOL output) {
    if (!view) return 0;
    ID3D11Resource *resource = nullptr;
    if (output) as_output_view(view)->GetResource(&resource);
    else as_input_view(view)->GetResource(&resource);
    ULONG_PTR identity = reinterpret_cast<ULONG_PTR>(resource);
    if (resource) resource->Release();
    return identity;
}
/* VP_IDENTITY_DIAG_END */

/* Identity refresh holds COM refs through GetDesc/Create/swap. No cached raw
 * resource scalar is used, so an old resource cannot disappear and ABA-alias.
 * These leases do not serialize the external DDI wrapper or its resource pointer. */
namespace {
static bool vp_refresh_log_admit() {
    static volatile LONG count;
    if (!virtio_vp_identity_enabled()) return false;
    LONG n=InterlockedIncrement(&count);
    if (n==11) virtio_vp_identity_emit(1,FALSE,"kind=vp_refresh truncated=1 refresh_pair_limit=10");
    return n<=10;
}
template<typename T> struct VPRefreshLease {
    T *ptr;
    explicit VPRefreshLease(T *p = nullptr, bool retain = false) : ptr(p) {
        if (ptr && retain) ptr->AddRef();
    }
    ~VPRefreshLease() { if (ptr) ptr->Release(); }
    VPRefreshLease(const VPRefreshLease&) = delete;
    VPRefreshLease& operator=(const VPRefreshLease&) = delete;
};
}
extern "C" void virtio_wddm_dxvk_video_retain_refresh_context(void *device, void *enumeration) {
    if (device) as_video_device(device)->AddRef();
    if (enumeration) as_enum(enumeration)->AddRef();
}
extern "C" void virtio_wddm_dxvk_video_release_refresh_context(void *device, void *enumeration) {
    if (enumeration) as_enum(enumeration)->Release();
    if (device) as_video_device(device)->Release();
}
extern "C" HRESULT virtio_wddm_dxvk_video_refresh_view(
        void *device, void *enumeration, void *current_resource, BOOL output, void **view) {
    if (!device || !enumeration || !current_resource || !view || !*view) return E_INVALIDARG;
    VPRefreshLease<ID3D11Resource> current(as_resource(current_resource), true);
    VPRefreshLease<ID3D11VideoDevice> dev(as_video_device(device), true);
    VPRefreshLease<ID3D11VideoProcessorEnumerator> enumerator(as_enum(enumeration), true);
    HRESULT hr = E_FAIL;
    bool log_refresh = false;
    try {
        if (output) {
            VPRefreshLease<ID3D11VideoProcessorOutputView> old(as_output_view(*view), true);
            VPRefreshLease<ID3D11Resource> actual;
            old.ptr->GetResource(&actual.ptr);
            if (actual.ptr == current.ptr) return S_OK;
            D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC desc = {};
            old.ptr->GetDesc(&desc);
            log_refresh=vp_refresh_log_admit();
            if (log_refresh) virtio_vp_identity_emit(1,FALSE,"kind=vp_refresh phase=before output=1 device=%p old_view=%p actual=%p current=%p",device,old.ptr,actual.ptr,current.ptr);
            VPRefreshLease<ID3D11VideoProcessorOutputView> replacement;
            hr=dev.ptr->CreateVideoProcessorOutputView(current.ptr,enumerator.ptr,&desc,&replacement.ptr);
            if (SUCCEEDED(hr) && !replacement.ptr) hr=E_FAIL;
            if (SUCCEEDED(hr)) {
                *view=replacement.ptr;
                replacement.ptr=nullptr; // Transfer the create reference to the DDI wrapper.
                old.ptr->Release(); // Drop the wrapper's old reference; local lease remains.
            }
        } else {
            VPRefreshLease<ID3D11VideoProcessorInputView> old(as_input_view(*view), true);
            VPRefreshLease<ID3D11Resource> actual;
            old.ptr->GetResource(&actual.ptr);
            if (actual.ptr == current.ptr) return S_OK;
            D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC desc = {};
            old.ptr->GetDesc(&desc);
            log_refresh=vp_refresh_log_admit();
            if (log_refresh) virtio_vp_identity_emit(1,FALSE,"kind=vp_refresh phase=before output=0 device=%p old_view=%p actual=%p current=%p",device,old.ptr,actual.ptr,current.ptr);
            VPRefreshLease<ID3D11VideoProcessorInputView> replacement;
            hr=dev.ptr->CreateVideoProcessorInputView(current.ptr,enumerator.ptr,&desc,&replacement.ptr);
            if (SUCCEEDED(hr) && !replacement.ptr) hr=E_FAIL;
            if (SUCCEEDED(hr)) {
                *view=replacement.ptr;
                replacement.ptr=nullptr;
                old.ptr->Release();
            }
        }
    } catch (...) {
        // Local leases release actual/current/old/partial replacement on unwind.
        hr=E_OUTOFMEMORY;
    }
    if (log_refresh || FAILED(hr)) virtio_vp_identity_emit(1,FAILED(hr),"kind=vp_refresh phase=after output=%u device=%p view=%p current=%p hr=0x%08lx",(unsigned)output,device,*view,current.ptr,(unsigned long)hr);
    return hr;
}

extern "C" HRESULT virtio_wddm_dxvk_video_create_input_view(
        void *video_device, void *resource, void *enumeration, UINT four_cc,
        UINT mip_slice, UINT first_array_slice, void **view) {
    if (!video_device || !resource || !enumeration || !view)
        return E_INVALIDARG;

    *view = nullptr;

    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC desc = {};
    desc.FourCC = four_cc;
    desc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    desc.Texture2D.MipSlice = mip_slice;
    desc.Texture2D.ArraySlice = first_array_slice;

    ID3D11VideoProcessorInputView *object = nullptr;
    HRESULT hr;
    try {
        hr = as_video_device(video_device)->CreateVideoProcessorInputView(
            as_resource(resource), as_enum(enumeration), &desc, &object);
    } catch (...) {
        if (object) object->Release();
        return E_OUTOFMEMORY;
    }
    if (FAILED(hr) || !object) {
        if (object) object->Release();
        return FAILED(hr) ? hr : E_FAIL;
    }
    *view = object;
    return hr;
}

extern "C" void virtio_wddm_dxvk_video_destroy_input_view(void *view) {
    if (view)
        as_input_view(view)->Release();
}

extern "C" HRESULT virtio_wddm_dxvk_video_create_output_view(
        void *video_device, void *resource, void *enumeration, UINT mip_slice,
        UINT first_array_slice, UINT array_size, void **view) {
    if (!video_device || !resource || !enumeration || !view)
        return E_INVALIDARG;

    *view = nullptr;

    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC desc = {};
    if (array_size > 1) {
        desc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2DARRAY;
        desc.Texture2DArray.MipSlice = mip_slice;
        desc.Texture2DArray.FirstArraySlice = first_array_slice;
        desc.Texture2DArray.ArraySize = array_size;
    } else {
        desc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        desc.Texture2D.MipSlice = mip_slice;
    }

    ID3D11VideoProcessorOutputView *object = nullptr;
    HRESULT hr;
    try {
        hr = as_video_device(video_device)->CreateVideoProcessorOutputView(
            as_resource(resource), as_enum(enumeration), &desc, &object);
    } catch (...) {
        if (object) object->Release();
        return E_OUTOFMEMORY;
    }
    if (FAILED(hr) || !object) {
        if (object) object->Release();
        return FAILED(hr) ? hr : E_FAIL;
    }
    *view = object;
    return hr;
}

extern "C" void virtio_wddm_dxvk_video_destroy_output_view(void *view) {
    if (view)
        as_output_view(view)->Release();
}

extern "C" void virtio_wddm_dxvk_video_set_output_target_rect(
        void *video_context, void *processor, BOOL enable, const RECT *rect) {
    if (!video_context || !processor)
        return;
    RECT zero = {};
    as_video_context(video_context)->VideoProcessorSetOutputTargetRect(
        as_processor(processor), enable, rect ? rect : &zero);
}

extern "C" void virtio_wddm_dxvk_video_set_output_background_color(
        void *video_context, void *processor, BOOL ycbcr, const float color[4]) {
    if (!video_context || !processor)
        return;
    const D3D11_VIDEO_COLOR value = color_from_floats(color);
    as_video_context(video_context)->VideoProcessorSetOutputBackgroundColor(
        as_processor(processor), ycbcr, &value);
}

extern "C" void virtio_wddm_dxvk_video_set_output_color_space(
        void *video_context, void *processor, UINT color_space_bits) {
    if (!video_context || !processor)
        return;
    const D3D11_VIDEO_PROCESSOR_COLOR_SPACE value = color_space_from_bits(color_space_bits);
    as_video_context(video_context)->VideoProcessorSetOutputColorSpace(
        as_processor(processor), &value);
}

extern "C" void virtio_wddm_dxvk_video_set_output_alpha_fill_mode(
        void *video_context, void *processor, UINT mode, UINT stream_index) {
    if (!video_context || !processor)
        return;
    as_video_context(video_context)->VideoProcessorSetOutputAlphaFillMode(
        as_processor(processor), static_cast<D3D11_VIDEO_PROCESSOR_ALPHA_FILL_MODE>(mode),
        stream_index);
}

extern "C" void virtio_wddm_dxvk_video_set_output_constriction(
        void *video_context, void *processor, BOOL enable, UINT width, UINT height) {
    if (!video_context || !processor)
        return;
    const SIZE size = { static_cast<LONG>(width), static_cast<LONG>(height) };
    as_video_context(video_context)->VideoProcessorSetOutputConstriction(
        as_processor(processor), enable, size);
}

extern "C" void virtio_wddm_dxvk_video_set_output_stereo_mode(
        void *video_context, void *processor, BOOL enable) {
    if (!video_context || !processor)
        return;
    as_video_context(video_context)->VideoProcessorSetOutputStereoMode(
        as_processor(processor), enable);
}

extern "C" void virtio_wddm_dxvk_video_set_stream_frame_format(
        void *video_context, void *processor, UINT stream_index, UINT format) {
    if (!video_context || !processor)
        return;
    as_video_context(video_context)->VideoProcessorSetStreamFrameFormat(
        as_processor(processor), stream_index,
        static_cast<D3D11_VIDEO_FRAME_FORMAT>(format));
}

extern "C" void virtio_wddm_dxvk_video_set_stream_color_space(
        void *video_context, void *processor, UINT stream_index, UINT color_space_bits) {
    if (!video_context || !processor)
        return;
    const D3D11_VIDEO_PROCESSOR_COLOR_SPACE value = color_space_from_bits(color_space_bits);
    as_video_context(video_context)->VideoProcessorSetStreamColorSpace(
        as_processor(processor), stream_index, &value);
}

extern "C" void virtio_wddm_dxvk_video_set_stream_output_rate(
        void *video_context, void *processor, UINT stream_index, UINT rate, BOOL repeat,
        UINT custom_numerator, UINT custom_denominator) {
    if (!video_context || !processor)
        return;
    DXGI_RATIONAL custom = { custom_numerator, custom_denominator };
    as_video_context(video_context)->VideoProcessorSetStreamOutputRate(
        as_processor(processor), stream_index,
        static_cast<D3D11_VIDEO_PROCESSOR_OUTPUT_RATE>(rate), repeat,
        custom_numerator ? &custom : nullptr);
}

extern "C" void virtio_wddm_dxvk_video_set_stream_source_rect(
        void *video_context, void *processor, UINT stream_index, BOOL enable,
        const RECT *rect) {
    if (!video_context || !processor)
        return;
    RECT zero = {};
    as_video_context(video_context)->VideoProcessorSetStreamSourceRect(
        as_processor(processor), stream_index, enable, rect ? rect : &zero);
}

extern "C" void virtio_wddm_dxvk_video_set_stream_dest_rect(
        void *video_context, void *processor, UINT stream_index, BOOL enable,
        const RECT *rect) {
    if (!video_context || !processor)
        return;
    RECT zero = {};
    as_video_context(video_context)->VideoProcessorSetStreamDestRect(
        as_processor(processor), stream_index, enable, rect ? rect : &zero);
}

extern "C" void virtio_wddm_dxvk_video_set_stream_alpha(
        void *video_context, void *processor, UINT stream_index, BOOL enable, float alpha) {
    if (!video_context || !processor)
        return;
    as_video_context(video_context)->VideoProcessorSetStreamAlpha(
        as_processor(processor), stream_index, enable, alpha);
}

extern "C" void virtio_wddm_dxvk_video_set_stream_palette(
        void *video_context, void *processor, UINT stream_index, UINT count,
        const UINT *entries) {
    if (!video_context || !processor || !entries)
        return;
    as_video_context(video_context)->VideoProcessorSetStreamPalette(
        as_processor(processor), stream_index, count, entries);
}

extern "C" void virtio_wddm_dxvk_video_set_stream_pixel_aspect_ratio(
        void *video_context, void *processor, UINT stream_index, BOOL enable,
        UINT source_numerator, UINT source_denominator,
        UINT destination_numerator, UINT destination_denominator) {
    if (!video_context || !processor)
        return;
    const DXGI_RATIONAL source = { source_numerator, source_denominator };
    const DXGI_RATIONAL destination = { destination_numerator, destination_denominator };
    as_video_context(video_context)->VideoProcessorSetStreamPixelAspectRatio(
        as_processor(processor), stream_index, enable, &source, &destination);
}

extern "C" void virtio_wddm_dxvk_video_set_stream_luma_key(
        void *video_context, void *processor, UINT stream_index, BOOL enable,
        float lower, float upper) {
    if (!video_context || !processor)
        return;
    as_video_context(video_context)->VideoProcessorSetStreamLumaKey(
        as_processor(processor), stream_index, enable, lower, upper);
}

extern "C" void virtio_wddm_dxvk_video_set_stream_stereo_format(
        void *video_context, void *processor, UINT stream_index, BOOL enable, UINT format,
        BOOL left_view_frame0, BOOL right_view_frame0, UINT flip_mode, int mono_offset) {
    if (!video_context || !processor)
        return;
    as_video_context(video_context)->VideoProcessorSetStreamStereoFormat(
        as_processor(processor), stream_index, enable,
        static_cast<D3D11_VIDEO_PROCESSOR_STEREO_FORMAT>(format), left_view_frame0,
        right_view_frame0, static_cast<D3D11_VIDEO_PROCESSOR_STEREO_FLIP_MODE>(flip_mode),
        mono_offset);
}

extern "C" void virtio_wddm_dxvk_video_set_stream_auto_processing_mode(
        void *video_context, void *processor, UINT stream_index, BOOL enable) {
    if (!video_context || !processor)
        return;
    as_video_context(video_context)->VideoProcessorSetStreamAutoProcessingMode(
        as_processor(processor), stream_index, enable);
}

extern "C" void virtio_wddm_dxvk_video_set_stream_filter(
        void *video_context, void *processor, UINT stream_index, UINT filter, BOOL enable,
        int value) {
    if (!video_context || !processor)
        return;
    as_video_context(video_context)->VideoProcessorSetStreamFilter(
        as_processor(processor), stream_index,
        static_cast<D3D11_VIDEO_PROCESSOR_FILTER>(filter), enable, value);
}

extern "C" void virtio_wddm_dxvk_video_set_stream_rotation(
        void *video_context, void *processor, UINT stream_index, BOOL enable, UINT rotation) {
    if (!video_context || !processor)
        return;
    as_video_context(video_context)->VideoProcessorSetStreamRotation(
        as_processor(processor), stream_index, enable,
        static_cast<D3D11_VIDEO_PROCESSOR_ROTATION>(rotation));
}

extern "C" HRESULT virtio_wddm_dxvk_video_blt(void *video_context, void *processor,
                                              void *output_view, UINT output_frame,
                                              UINT stream_count,
                                              const VIRTIO_WDDM_VideoStream *streams) {
    if (!video_context || !processor || !output_view || !streams)
        return E_INVALIDARG;
    if (stream_count == 0 || stream_count > kMaxBlitStreams)
        return E_INVALIDARG;

    D3D11_VIDEO_PROCESSOR_STREAM translated[kMaxBlitStreams] = {};
    for (UINT i = 0; i < stream_count; i++)
        translated[i] = stream_from_ddi(streams[i]);

    /* DXVK's blit allocates its command objects on the fly and does not catch
     * anything itself. An exception must not unwind into the DDI/runtime, so
     * the failure is turned into an HRESULT here instead of taking the app
     * down. Resource errors (unsupported format, relocation failure) are
     * already reported by DXVK as an error and leave nothing to draw; that
     * path still returns S_OK from DXVK, which is its documented behaviour. */
    try {
        return as_video_context(video_context)->VideoProcessorBlt(
            as_processor(processor), as_output_view(output_view), output_frame,
            stream_count, translated);
    } catch (...) {
        return E_FAIL;
    }
}

struct VideoReadMapping {
    ID3D11Buffer *direct[3] = {};
    UINT directCount = 0;
    ID3D11Buffer *staging = nullptr;

    void unmapDirect(ID3D11DeviceContext *context) {
        while (directCount)
            context->Unmap(direct[--directCount], 0);
    }
};

static bool video_read_range_valid(const VIRTIO_WDDM_VideoReadRange &range, bool &direct) {
    if (!range.resource || !range.size)
        return false;
    ID3D11Resource *src = as_resource(range.resource);
    D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    src->GetType(&dimension);
    if (dimension != D3D11_RESOURCE_DIMENSION_BUFFER)
        return false;

    D3D11_BUFFER_DESC desc = {};
    static_cast<ID3D11Buffer *>(src)->GetDesc(&desc);
    direct = desc.Usage == D3D11_USAGE_DYNAMIC && desc.BindFlags == D3D11_BIND_DECODER &&
             desc.CPUAccessFlags == D3D11_CPU_ACCESS_WRITE;
    return range.offset <= desc.ByteWidth && range.size <= desc.ByteWidth - range.offset;
}

extern "C" HRESULT virtio_wddm_dxvk_video_map_buffer_ranges(
    void *d3d11_device, void *d3d11_context, VIRTIO_WDDM_VideoReadRange *ranges,
    UINT count, void **staging_buffer) {
    if (!d3d11_device || !d3d11_context || !ranges || !count || !staging_buffer)
        return E_INVALIDARG;
    *staging_buffer = nullptr;

    auto mapping = std::unique_ptr<VideoReadMapping>(new (std::nothrow) VideoReadMapping);
    if (!mapping)
        return E_OUTOFMEMORY;
    bool allDirect = count <= ARRAYSIZE(mapping->direct);
    UINT width = 0;
    for (UINT i = 0; i < count; i++) {
        bool direct = false;
        if (!video_read_range_valid(ranges[i], direct) || width > UINT_MAX - ranges[i].size)
            return E_INVALIDARG;
        allDirect &= direct;
        width += ranges[i].size;
    }

    D3D11_BUFFER_DESC desc = {};
    desc.ByteWidth = width;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

    ID3D11Device *device = static_cast<ID3D11Device *>(d3d11_device);
    ID3D11DeviceContext *context = static_cast<ID3D11DeviceContext *>(d3d11_context);

    // These resources belong to our internal DXVK device. Its READ map of a
    // host-visible buffer synchronizes pending writes and returns the current
    // discard slice. The runtime holds the input resources throughout submit.
    if (allDirect) {
        for (UINT i = 0; i < count; ++i) {
            auto *buffer = static_cast<ID3D11Buffer *>(as_resource(ranges[i].resource));
            // A submission may name two ranges of the same resource.
            UINT first = 0;
            while (first < i && ranges[first].resource != ranges[i].resource)
                ++first;
            if (first < i) {
                ranges[i].data = static_cast<const char *>(ranges[first].data)
                               - ranges[first].offset + ranges[i].offset;
                continue;
            }
            D3D11_MAPPED_SUBRESOURCE src = {};
            if (FAILED(context->Map(buffer, 0, D3D11_MAP_READ, 0, &src))) {
                mapping->unmapDirect(context);
                break;
            }
            mapping->direct[mapping->directCount++] = buffer;
            ranges[i].data = static_cast<const char *>(src.pData) + ranges[i].offset;
        }
        if (mapping->directCount) {
            *staging_buffer = mapping.release();
            return S_OK;
        }
    }

    ID3D11Buffer *staging = nullptr;
    HRESULT hr = device->CreateBuffer(&desc, nullptr, &staging);
    if (FAILED(hr) || !staging)
        return FAILED(hr) ? hr : E_FAIL;

    UINT dst_offset = 0;
    for (UINT i = 0; i < count; i++) {
        const auto &range = ranges[i];
        const D3D11_BOX box = {range.offset, 0, 0, range.offset + range.size, 1, 1};
        context->CopySubresourceRegion(staging, 0, dst_offset, 0, 0,
                                       as_resource(range.resource), 0, &box);
        dst_offset += range.size;
    }

    /* Blocking Map submits and waits for the staging buffer's write. */
    D3D11_MAPPED_SUBRESOURCE mapped = {};
    hr = context->Map(staging, 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(hr)) {
        staging->Release();
        return hr;
    }
    const auto *data = static_cast<const char *>(mapped.pData);
    for (UINT i = 0; i < count; i++) {
        ranges[i].data = data;
        data += ranges[i].size;
    }
    mapping->staging = staging;
    *staging_buffer = mapping.release();
    return S_OK;
}

extern "C" void virtio_wddm_dxvk_video_unmap_buffer_ranges(void *d3d11_context, void *staging) {
    std::unique_ptr<VideoReadMapping> mapping(static_cast<VideoReadMapping *>(staging));
    auto *context = static_cast<ID3D11DeviceContext *>(d3d11_context);
    mapping->unmapDirect(context);
    if (mapping->staging) {
        context->Unmap(mapping->staging, 0);
        mapping->staging->Release();
    }
}

extern "C" HRESULT virtio_wddm_dxvk_video_read_buffer(void *d3d11_device,
                                                      void *d3d11_context,
                                                      void *resource, UINT offset,
                                                      UINT size, void *dst) {
    if (!dst)
        return E_INVALIDARG;
    VIRTIO_WDDM_VideoReadRange range = {resource, offset, size, nullptr};
    void *staging = nullptr;
    HRESULT hr = virtio_wddm_dxvk_video_map_buffer_ranges(
        d3d11_device, d3d11_context, &range, 1, &staging);
    if (SUCCEEDED(hr)) {
        memcpy(dst, range.data, size);
        virtio_wddm_dxvk_video_unmap_buffer_ranges(d3d11_context, staging);
    }
    return hr;
}

/* P-BATCH P010: the two packed 4:2:0 layouts the decode path moves between, as
 * V4L2 fourccs (VM_FRAME_INFO::FourCC and, for the texture, its DXGI_FORMAT). */
constexpr UINT kFourCCNv12 = 0x3231564Eu; /* 'NV12' */
constexpr UINT kFourCCP010 = 0x30313050u; /* 'P010' */

/* P-BATCH P010: can the internal DXVK device create a 2D texture of `format`?
 *
 * The DDI asks this before it advertises DXGI_FORMAT_P010 as a decode output
 * surface. DXVK's CheckFormatSupport maps the format through its DXGI table
 * (dxgi_format.cpp:816 -> VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16)
 * and sets D3D11_FORMAT_SUPPORT_TEXTURE2D only when the Vulkan device supports
 * sampled/storage 2D images of it, so the answer also covers the multiplane
 * view formats (d3d11_device.cpp:2337). Pure CPU-side lookup. */
extern "C" HRESULT virtio_wddm_dxvk_video_format_supported(void *d3d11_device, UINT format,
                                                          BOOL *supported) {
    if (!d3d11_device || !supported)
        return E_INVALIDARG;
    *supported = FALSE;

    UINT flags = 0;
    HRESULT hr = static_cast<ID3D11Device *>(d3d11_device)
                     ->CheckFormatSupport(static_cast<DXGI_FORMAT>(format), &flags);
    if (FAILED(hr))
        return hr;
    *supported = (flags & D3D11_FORMAT_SUPPORT_TEXTURE2D) ? TRUE : FALSE;
    return S_OK;
}

/* P-BATCH P010: write one decoded frame into the decoder output texture, in the
 * layout the texture declares.
 *
 * `fourcc` is the layout of `data` and must equal the texture's format; the DDI
 * converts a frame whose host layout differs from the surface before calling
 * this (d3d11_video.c:decoder_convert_420), so only staging is left here. DXVK's
 * UpdateSubresource understands the multi-plane formats (it packs each plane
 * tight into its staging buffer and copies plane by plane) and uses the internal
 * context the UMD already owns, so the pixels land on the same Vulkan queue as
 * the blit that consumes them. A box is always passed: the output texture may be
 * larger than the decoded picture, and the default (whole-subresource) update
 * would read past the end of our buffer.
 *
 * The packed source layout is the same for both formats: 'stride' bytes per row
 * for the Y plane and for the interleaved UV plane, which starts at
 * stride * height. For P010 a row holds width * 2 bytes on both planes (the UV
 * row is width/2 sample pairs of 2 words each), which is why `row_bytes` below
 * doubles for P010.
 *
 * P2-2j: `subresource` comes from the decoder output view (MipSlice +
 * ArraySlice * MipLevels). A player's decode pool is one texture with many
 * array slices and DecoderBeginFrame picks a different slice per frame, so
 * hard-coding 0 wrote every frame into slice 0 and left the slice the renderer
 * actually sampled at zero -> Y=0, U=V=0 -> flat green (measured: 0,135,0). */
extern "C" void virtio_wddm_dxvk_video_release_upload_pool(VIRTIO_WDDM_VideoUploadPool *pool) {
    for (void *&entry : pool->textures) {
        if (entry)
            static_cast<ID3D11Texture2D *>(entry)->Release();
        entry = nullptr;
    }
    pool->next = 0;
}

// The decoder owns the ring. A blocking WRITE map waits for a previous copy
// from the same slot before its contents may be overwritten.
static bool upload_nv12_from_pool(VIRTIO_WDDM_VideoUploadPool *pool, ID3D11DeviceContext *context,
                                 ID3D11Texture2D *dst, UINT subresource, const D3D11_BOX &box,
                                 const void *data, UINT stride) {
    auto *src = static_cast<ID3D11Texture2D *>(pool->textures[pool->next]);
    D3D11_TEXTURE2D_DESC desc = {};
    if (src) {
        src->GetDesc(&desc);
        if (desc.Width != box.right || desc.Height != box.bottom) {
            virtio_wddm_dxvk_video_release_upload_pool(pool);
            src = nullptr;
        }
    }
    if (!src) {
        desc.Width = box.right;
        desc.Height = box.bottom;
        desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
        desc.Format = DXGI_FORMAT_NV12;
        desc.Usage = D3D11_USAGE_STAGING;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        ID3D11Device *device = nullptr;
        dst->GetDevice(&device);
        HRESULT hr = device->CreateTexture2D(&desc, nullptr, &src);
        device->Release();
        if (FAILED(hr))
            return false;
        pool->textures[pool->next] = src;
    }
    D3D11_MAPPED_SUBRESOURCE mapped = {};
    if (FAILED(context->Map(src, 0, D3D11_MAP_WRITE, 0, &mapped)))
        return false;
    const auto *input = static_cast<const BYTE *>(data);
    auto *output = static_cast<BYTE *>(mapped.pData);
    const size_t rows = size_t(box.bottom) + box.bottom / 2;
    if (mapped.RowPitch == stride && stride == box.right)
        memcpy(output, input, rows * stride);
    else
        for (size_t y = 0; y < rows; ++y)
            memcpy(output + y * mapped.RowPitch, input + y * stride, box.right);
    context->Unmap(src, 0);
    context->CopySubresourceRegion(dst, subresource, 0, 0, 0, src, 0, &box);
    pool->next = (pool->next + 1) % ARRAYSIZE(pool->textures);
    return true;
}

extern "C" HRESULT virtio_wddm_dxvk_video_upload_frame(VIRTIO_WDDM_VideoUploadPool *pool, void *d3d11_context, void *resource,
                                                       UINT subresource, const void *data,
                                                       UINT width, UINT height, UINT stride,
                                                       UINT fourcc) {
    if (!d3d11_context || !resource || !data || width == 0 || height == 0)
        return E_INVALIDARG;
    if (fourcc != kFourCCNv12 && fourcc != kFourCCP010)
        return E_INVALIDARG;
    /* 4:2:0 is 2x2-subsampled: odd dimensions have no valid UV plane. */
    if ((width & 1u) || (height & 1u))
        return E_INVALIDARG;

    const bool p010 = fourcc == kFourCCP010;
    const UINT row_bytes = p010 ? width * 2u : width;
    if (stride < row_bytes)
        return E_INVALIDARG;

    ID3D11Resource *dst = as_resource(resource);
    D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    dst->GetType(&dimension);
    if (dimension != D3D11_RESOURCE_DIMENSION_TEXTURE2D)
        return E_INVALIDARG;

    ID3D11Texture2D *texture = static_cast<ID3D11Texture2D *>(dst);
    D3D11_TEXTURE2D_DESC desc = {};
    texture->GetDesc(&desc);
    VTRACE("dx11um upload: enter tex=%p sub=%u %ux%u stride=%u fourcc=%08x desc=%ux%u "
           "fmt=%u mips=%u array=%u", resource, subresource, width, height, stride,
           fourcc, desc.Width, desc.Height, (UINT)desc.Format, desc.MipLevels,
           desc.ArraySize);
    if (desc.Format != (p010 ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12) || width > desc.Width ||
        height > desc.Height)
        return E_INVALIDARG;

    /* The subresource must be a slice of this texture, otherwise DXVK would
     * silently write nothing. */
    if (subresource >= desc.MipLevels * desc.ArraySize)
        return E_INVALIDARG;

    const D3D11_BOX box = { 0, 0, 0, width, height, 1 };
    if (pool && !p010 && upload_nv12_from_pool(pool, static_cast<ID3D11DeviceContext *>(d3d11_context),
                                            texture, subresource, box, data, stride))
        return S_OK;
    VTRACE("dx11um upload: calling UpdateSubresource (box %ux%u sub=%u src=%p)",
           width, height, subresource, data);
    static_cast<ID3D11DeviceContext *>(d3d11_context)->UpdateSubresource(
        dst, subresource, &box, data, stride, stride * height);
    VTRACE("dx11um upload: UpdateSubresource returned");
    return S_OK;
}

/* OWNED-CAPTURE: see the header.  Nothing here knows about the media driver;
 * it only makes textures the decoder can write and says where their bytes are. */
extern "C" void virtio_wddm_dxvk_video_owned_destroy(VIRTIO_WDDM_VideoOwnedRing *ring) {
    if (!ring)
        return;
    for (UINT i = 0; i < VIRTIO_WDDM_OWNED_MAX; ++i) {
        if (ring->textures[i])
            static_cast<ID3D11Texture2D *>(ring->textures[i])->Release();
        ring->textures[i] = nullptr;
        ring->addresses[i] = 0;
    }
    ring->count = ring->width = ring->height = ring->length = 0;
}

extern "C" HRESULT virtio_wddm_dxvk_video_owned_create(void *d3d11_device, void *d3d11_context,
                                                       UINT width, UINT height, UINT sizeimage,
                                                       UINT count, VIRTIO_WDDM_VideoOwnedRing *ring) {
    if (!d3d11_device || !d3d11_context || !ring || count == 0 || count > VIRTIO_WDDM_OWNED_MAX ||
        width == 0 || height == 0 || (width & 1u) || (height & 1u) || sizeimage == 0)
        return E_INVALIDARG;
    virtio_wddm_dxvk_video_owned_destroy(ring);

    const UINT64 packed = UINT64(width) * height * 3u / 2u;
    const UINT64 length = (UINT64(sizeimage) + 4095u) & ~UINT64(4095u);
    /* What the texture owns for certain: its bytes, rounded up to DXVK's 64 KiB
     * pages (checked below through the start address). */
    const UINT64 owned = (packed + 65535u) & ~UINT64(65535u);
    if (length > owned || length > 0x7FFFFFFFu) {
        VTRACE("dx11um owned: a %ux%u texture owns %llu bytes, the decoder wants %llu -> not usable",
               width, height, (unsigned long long)owned, (unsigned long long)length);
        return E_NOTIMPL;
    }

    auto *device = static_cast<ID3D11Device *>(d3d11_device);
    auto *context = static_cast<ID3D11DeviceContext *>(d3d11_context);
    D3D11_TEXTURE2D_DESC desc = {};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
    desc.Format = DXGI_FORMAT_NV12;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    for (UINT i = 0; i < count; ++i) {
        ID3D11Texture2D *texture = nullptr;
        HRESULT hr = device->CreateTexture2D(&desc, nullptr, &texture);
        if (FAILED(hr)) {
            virtio_wddm_dxvk_video_owned_destroy(ring);
            return hr;
        }
        ring->textures[i] = texture;
        D3D11_MAPPED_SUBRESOURCE mapped = {};
        hr = context->Map(texture, 0, D3D11_MAP_WRITE, 0, &mapped);
        if (FAILED(hr)) {
            virtio_wddm_dxvk_video_owned_destroy(ring);
            return hr;
        }
        const auto address = reinterpret_cast<uintptr_t>(mapped.pData);
        const UINT pitch = mapped.RowPitch;
        context->Unmap(texture, 0);
        if (pitch != width || address == 0 || (address & 65535u) != 0) {
            VTRACE("dx11um owned: texture %u of %ux%u is at %p with a row of %u bytes -> not usable "
                   "(wants a row of %u and a 64 KiB boundary)", i, width, height,
                   reinterpret_cast<void *>(address), pitch, width);
            virtio_wddm_dxvk_video_owned_destroy(ring);
            return E_NOTIMPL;
        }
        ring->addresses[i] = address;
    }
    ring->count = count;
    ring->width = width;
    ring->height = height;
    ring->length = UINT(length);
    return S_OK;
}

extern "C" HRESULT virtio_wddm_dxvk_video_owned_copy(const VIRTIO_WDDM_VideoOwnedRing *ring,
                                                     void *d3d11_context, UINT index,
                                                     void *resource, UINT subresource,
                                                     UINT width, UINT height) {
    if (!ring || !d3d11_context || !resource || index >= ring->count || !ring->textures[index])
        return E_INVALIDARG;
    ID3D11Resource *dst = as_resource(resource);
    D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    dst->GetType(&dimension);
    if (dimension != D3D11_RESOURCE_DIMENSION_TEXTURE2D)
        return E_INVALIDARG;
    D3D11_TEXTURE2D_DESC desc = {};
    static_cast<ID3D11Texture2D *>(dst)->GetDesc(&desc);
    if (desc.Format != DXGI_FORMAT_NV12 || subresource >= desc.MipLevels * desc.ArraySize)
        return E_INVALIDARG;
    /* The picture's rows that both textures have; 4:2:0 wants even sizes. */
    width = (width < ring->width ? width : ring->width);
    height = (height < ring->height ? height : ring->height);
    width = (width < desc.Width ? width : desc.Width) & ~1u;
    height = (height < desc.Height ? height : desc.Height) & ~1u;
    if (width == 0 || height == 0)
        return E_INVALIDARG;
    const D3D11_BOX box = { 0, 0, 0, width, height, 1 };
    static_cast<ID3D11DeviceContext *>(d3d11_context)->CopySubresourceRegion(
        dst, subresource, 0, 0, 0, static_cast<ID3D11Texture2D *>(ring->textures[index]), 0, &box);
    return S_OK;
}

extern "C" HRESULT virtio_wddm_dxvk_video_owned_idle(const VIRTIO_WDDM_VideoOwnedRing *ring,
                                                     void *d3d11_context, UINT index,
                                                     UINT wait_ms) {
    if (!ring || !d3d11_context || index >= ring->count || !ring->textures[index])
        return E_INVALIDARG;
    auto *context = static_cast<ID3D11DeviceContext *>(d3d11_context);
    auto *texture = static_cast<ID3D11Texture2D *>(ring->textures[index]);
    /* A write map that must not wait is DXVK's own question "is the GPU still
     * using this buffer?": it answers without moving the texture to other
     * memory (a waiting write map would, to spare the wait) and flushes the
     * commands that use it.  A granted map changes nothing: same memory. */
    const DWORD start = GetTickCount();
    for (UINT spin = 0;; ++spin) {
        D3D11_MAPPED_SUBRESOURCE mapped = {};
        HRESULT hr = context->Map(texture, 0, D3D11_MAP_WRITE, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
        if (SUCCEEDED(hr)) {
            const auto address = reinterpret_cast<uintptr_t>(mapped.pData);
            context->Unmap(texture, 0);
            return address == ring->addresses[index] ? S_OK : E_UNEXPECTED;
        }
        if (hr != DXGI_ERROR_WAS_STILL_DRAWING)
            return hr;
        if (wait_ms == 0 || GetTickCount() - start >= wait_ms)
            return S_FALSE;
        if (spin == 0)
            context->Flush();
        Sleep(spin < 16 ? 0 : 1);
    }
}

/* P2-2J diag v3: read one subresource back and report plane means. Read-only:
 * a staging copy plus a Map, no state the app can observe. This is the only way
 * to answer two questions on the guest (no debugger there):
 *   1. did the decode upload actually land in the subresource the video-processor
 *      input view samples? (call it on the decoder texture after the upload)
 *   2. what did the blit actually write? (call it on the output view's texture)
 * NV12 -> mean_a/b/c = Y / U / V; P010 -> the same three as 10-bit code values
 * (word >> 6, i.e. 0..1023, so an 8-bit picture shows Y * 4); B8G8R8A8 ->
 * mean_a/b/c = R / G / B. */
extern "C" HRESULT virtio_wddm_dxvk_video_tex_stats(void *d3d11_device,
                                                    void *d3d11_context,
                                                    void *resource, UINT subresource,
                                                    double *mean_a, double *mean_b,
                                                    double *mean_c, UINT *samples) {
    if (!d3d11_device || !d3d11_context || !resource || !mean_a || !mean_b || !mean_c)
        return E_INVALIDARG;

    ID3D11Resource *src = as_resource(resource);
    D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    src->GetType(&dimension);
    if (dimension != D3D11_RESOURCE_DIMENSION_TEXTURE2D)
        return E_INVALIDARG;

    ID3D11Texture2D *texture = static_cast<ID3D11Texture2D *>(src);
    D3D11_TEXTURE2D_DESC desc = {};
    texture->GetDesc(&desc);
    if (subresource >= desc.MipLevels * desc.ArraySize)
        return E_INVALIDARG;
    if (desc.Format != DXGI_FORMAT_NV12 && desc.Format != DXGI_FORMAT_P010 &&
        desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM)
        return E_INVALIDARG;

    D3D11_TEXTURE2D_DESC staging_desc = desc;
    staging_desc.MipLevels = 1;
    staging_desc.ArraySize = 1;
    staging_desc.Usage = D3D11_USAGE_STAGING;
    staging_desc.BindFlags = 0;
    staging_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    staging_desc.MiscFlags = 0;

    ID3D11Device *device = static_cast<ID3D11Device *>(d3d11_device);
    ID3D11DeviceContext *context = static_cast<ID3D11DeviceContext *>(d3d11_context);

    ID3D11Texture2D *staging = nullptr;
    HRESULT hr = device->CreateTexture2D(&staging_desc, nullptr, &staging);
    if (FAILED(hr) || !staging)
        return FAILED(hr) ? hr : E_FAIL;
    VTRACE("dx11um tex_stats: staging %ux%u fmt=%u created, copying sub=%u",
           staging_desc.Width, staging_desc.Height, (UINT)staging_desc.Format, subresource);

    context->CopySubresourceRegion(staging, 0, 0, 0, 0, src, subresource, nullptr);
    context->Flush();
    VTRACE("dx11um tex_stats: copy queued + flushed, mapping (waits for the GPU)");

    D3D11_MAPPED_SUBRESOURCE mapped = {};
    hr = context->Map(staging, 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(hr) || !mapped.pData) {
        staging->Release();
        return FAILED(hr) ? hr : E_FAIL;
    }
    VTRACE("dx11um tex_stats: map returned pitch=%u pData=%p", mapped.RowPitch, mapped.pData);

    const BYTE *base = static_cast<const BYTE *>(mapped.pData);
    const UINT row_pitch = mapped.RowPitch;
    double sum_a = 0.0, sum_b = 0.0, sum_c = 0.0;
    unsigned long long count = 0;

    if (desc.Format == DXGI_FORMAT_NV12 || desc.Format == DXGI_FORMAT_P010) {
        /* P-BATCH P010: the same two planes, 1 or 2 bytes per sample. For P010
         * the mean is reported in 10-bit code values (the 16-bit word holds the
         * sample in bits 15:6, hence >> 6), so an 8-bit picture reads Y * 4. */
        const bool p010 = desc.Format == DXGI_FORMAT_P010;
        for (UINT y = 0; y < desc.Height; y++) {
            const BYTE *row = base + (size_t)y * row_pitch;
            for (UINT x = 0; x < desc.Width; x++) {
                if (p010)
                    sum_a += (double)(reinterpret_cast<const uint16_t *>(row)[x] >> 6);
                else
                    sum_a += row[x];
            }
        }
        count = (unsigned long long)desc.Width * desc.Height;
        sum_a /= (double)count;

        /* VP9FIX2 (2026-10-25): the UV plane has desc.Height / 2 rows, and each
         * row holds the interleaved U/V pairs.  The old code walked it with the
         * Y-plane row index (y, up to desc.Height - 2) and so read up to
         * row_pitch * (desc.Height - 2) bytes past the start of the UV plane,
         * i.e. ~1 MB past the end of a 1920x1088 NV12 slice.  Iterating pairs
         * with the row index y / 2 reads exactly the plane: the whole read is
         * now row_pitch * desc.Height * 3 / 2 = the image size. */
        const BYTE *uv = base + (size_t)row_pitch * desc.Height;
        unsigned long long uv_count = 0;
        for (UINT y = 0; y + 1 < desc.Height; y += 2) {
            const BYTE *row = uv + (size_t)(y / 2u) * row_pitch;
            for (UINT x = 0; x + 1 < desc.Width; x += 2) {
                if (p010) {
                    const uint16_t *pair = reinterpret_cast<const uint16_t *>(row) + x;
                    sum_b += (double)(pair[0] >> 6);
                    sum_c += (double)(pair[1] >> 6);
                } else {
                    sum_b += row[x];
                    sum_c += row[x + 1];
                }
                uv_count++;
            }
        }
        if (uv_count) {
            sum_b /= (double)uv_count;
            sum_c /= (double)uv_count;
        }
    } else {
        for (UINT y = 0; y < desc.Height; y++) {
            const BYTE *row = base + (size_t)y * row_pitch;
            for (UINT x = 0; x < desc.Width; x++) {
                sum_c += row[(size_t)x * 4 + 0]; /* B */
                sum_b += row[(size_t)x * 4 + 1]; /* G */
                sum_a += row[(size_t)x * 4 + 2]; /* R */
            }
        }
        count = (unsigned long long)desc.Width * desc.Height;
        sum_a /= (double)count;
        sum_b /= (double)count;
        sum_c /= (double)count;
    }

    context->Unmap(staging, 0);
    staging->Release();
    VTRACE("dx11um tex_stats: done Y=%.2f U=%.2f V=%.2f (%llu px)", sum_a, sum_b,
           sum_c, count);

    *mean_a = sum_a;
    *mean_b = sum_b;
    *mean_c = sum_c;
    if (samples)
        *samples = (UINT)count;
    return S_OK;
}
