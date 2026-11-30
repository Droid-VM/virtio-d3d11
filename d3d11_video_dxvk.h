#pragma once

/* M2: bridge between the D3D11 video DDI (d3d11_video.c) and the DXVK video
 * processor that this UMD already links into dx11um_virtio.dll.
 *
 * The UMD owns an internal DXVK ID3D11Device1 / ID3D11DeviceContext1
 * (VIRTIO_WDDM_Device::base.pDev1 / pCtx1, created in device.c). DXVK's
 * D3D11 implementation exposes ID3D11VideoDevice on that device and
 * ID3D11VideoContext on that context; the actual YUV->RGB conversion and
 * scaling are DXVK's video processor (src/d3d11/d3d11_video.cpp), which draws
 * a full-screen triangle with d3d11_video_blit_vert/frag into the output view
 * and scales through the viewport.
 *
 * d3d11_video.c is C and must not include the C++ D3D11 runtime headers that
 * DXVK's interfaces need; this header therefore speaks only plain Windows
 * types (windows.h) and passes every COM object as void *. The .cpp side does
 * the QueryInterface and the argument translation. That keeps the DDI
 * translation unit free of any d3d11.h <-> d3d10umddi.h ordering tricks.
 *
 * Lifetime: every object returned by a create_* call is owned by the caller
 * (one AddRef) and must be released with the matching destroy_* call. Objects
 * are plain DXVK COM pointers, so a 0/NULL pointer is always accepted. */

#include <windows.h>
/* VP_IDENTITY_DIAG_BEGIN */
/* Scalar observation only. GetResource reference is released before return. */
#ifdef __cplusplus
extern "C" {
#endif
ULONG_PTR virtio_wddm_dxvk_video_view_resource_identity(void *view, BOOL output);
#ifdef __cplusplus
}
#endif
/* VP_IDENTITY_DIAG_END */

#ifdef __cplusplus
extern "C" {
#endif

/* VP identity refresh: retained device/enumerator outlive their DDI wrappers.
 * refresh leaves the old view untouched on failure; caller must refuse BLT. */
void virtio_wddm_dxvk_video_retain_refresh_context(void *device, void *enumeration);
void virtio_wddm_dxvk_video_release_refresh_context(void *device, void *enumeration);
HRESULT virtio_wddm_dxvk_video_refresh_view(void *device, void *enumeration,
    void *current_resource, BOOL output, void **view);

/* D3D11_1DDI_VIDEO_PROCESSOR_CONTENT_DESC, field for field, so the C side does
 * not have to hand the bridge any DDI-specific type. Enum values (frame
 * format, usage) are passed through unchanged: D3D11_1DDI_VIDEO_FRAME_FORMAT
 * and D3D11_VIDEO_FRAME_FORMAT have identical numeric values, likewise
 * D3D11_1DDI_VIDEO_USAGE / D3D11_VIDEO_USAGE. */
typedef struct {
    UINT frame_format;
    UINT input_numerator;
    UINT input_denominator;
    UINT input_width;
    UINT input_height;
    UINT output_numerator;
    UINT output_denominator;
    UINT output_width;
    UINT output_height;
    UINT usage;
} VIRTIO_WDDM_VideoContentDesc;

/* One D3D11_VIDEO_PROCESSOR_STREAM with the fields this driver supports.
 * Deinterlacing (past/future frames) and stereo (right surface) are refused by
 * the DDI before it gets here, so there are no pointers for them. */
typedef struct {
    BOOL enable;
    UINT output_index;
    UINT input_frame_or_field;
    void *input_view; /* ID3D11VideoProcessorInputView *, or NULL */
} VIRTIO_WDDM_VideoStream;

/* Query the internal DXVK device/context for the video interfaces.
 * d3d11_device / d3d11_context are the UMD's base.pDev1 / base.pCtx1.
 * On success both outputs carry one reference each. */
HRESULT virtio_wddm_dxvk_video_get(void *d3d11_device, void *d3d11_context,
                                   void **video_device, void **video_context);
void virtio_wddm_dxvk_video_release(void *video_device, void *video_context);

/* Video processor enumerator (ID3D11VideoProcessorEnumerator). */
HRESULT virtio_wddm_dxvk_video_create_enum(void *video_device,
                                           const VIRTIO_WDDM_VideoContentDesc *desc,
                                           void **enumeration);
void virtio_wddm_dxvk_video_destroy_enum(void *enumeration);

/* Video processor (ID3D11VideoProcessor). */
HRESULT virtio_wddm_dxvk_video_create_processor(void *video_device, void *enumeration,
                                                UINT rate_conversion_index, void **processor);
void virtio_wddm_dxvk_video_destroy_processor(void *processor);

/* Video processor input view (ID3D11VideoProcessorInputView). `resource` is the
 * ID3D11Resource * of the DDI resource (VIRTIO_WDDM_Resource::base.pResource). */
HRESULT virtio_wddm_dxvk_video_create_input_view(void *video_device, void *resource,
                                                 void *enumeration, UINT four_cc,
                                                 UINT mip_slice, UINT first_array_slice,
                                                 void **view);
void virtio_wddm_dxvk_video_destroy_input_view(void *view);

/* Video processor output view (ID3D11VideoProcessorOutputView). */
HRESULT virtio_wddm_dxvk_video_create_output_view(void *video_device, void *resource,
                                                  void *enumeration, UINT mip_slice,
                                                  UINT first_array_slice, UINT array_size,
                                                  void **view);
void virtio_wddm_dxvk_video_destroy_output_view(void *view);

/* State forwarding. The DDI setters are all void, so these are void too; a
 * NULL context/processor is a no-op rather than a crash. `color_space_bits` is
 * the 32-bit D3D11_VIDEO_PROCESSOR_COLOR_SPACE value (same layout as
 * D3D11_1DDI_VIDEO_PROCESSOR_COLOR_SPACE). `color` is the four float
 * components of D3D11_VIDEO_COLOR (RGBA or YCbCrA). */
void virtio_wddm_dxvk_video_set_output_target_rect(void *video_context, void *processor,
                                                   BOOL enable, const RECT *rect);
void virtio_wddm_dxvk_video_set_output_background_color(void *video_context, void *processor,
                                                        BOOL ycbcr, const float color[4]);
void virtio_wddm_dxvk_video_set_output_color_space(void *video_context, void *processor,
                                                   UINT color_space_bits);
void virtio_wddm_dxvk_video_set_output_alpha_fill_mode(void *video_context, void *processor,
                                                       UINT mode, UINT stream_index);
void virtio_wddm_dxvk_video_set_output_constriction(void *video_context, void *processor,
                                                    BOOL enable, UINT width, UINT height);
void virtio_wddm_dxvk_video_set_output_stereo_mode(void *video_context, void *processor,
                                                   BOOL enable);

void virtio_wddm_dxvk_video_set_stream_frame_format(void *video_context, void *processor,
                                                    UINT stream_index, UINT format);
void virtio_wddm_dxvk_video_set_stream_color_space(void *video_context, void *processor,
                                                   UINT stream_index, UINT color_space_bits);
void virtio_wddm_dxvk_video_set_stream_output_rate(void *video_context, void *processor,
                                                   UINT stream_index, UINT rate, BOOL repeat,
                                                   UINT custom_numerator, UINT custom_denominator);
void virtio_wddm_dxvk_video_set_stream_source_rect(void *video_context, void *processor,
                                                   UINT stream_index, BOOL enable,
                                                   const RECT *rect);
void virtio_wddm_dxvk_video_set_stream_dest_rect(void *video_context, void *processor,
                                                 UINT stream_index, BOOL enable,
                                                 const RECT *rect);
void virtio_wddm_dxvk_video_set_stream_alpha(void *video_context, void *processor,
                                             UINT stream_index, BOOL enable, float alpha);
void virtio_wddm_dxvk_video_set_stream_palette(void *video_context, void *processor,
                                               UINT stream_index, UINT count,
                                               const UINT *entries);
void virtio_wddm_dxvk_video_set_stream_pixel_aspect_ratio(void *video_context, void *processor,
                                                          UINT stream_index, BOOL enable,
                                                          UINT source_numerator,
                                                          UINT source_denominator,
                                                          UINT destination_numerator,
                                                          UINT destination_denominator);
void virtio_wddm_dxvk_video_set_stream_luma_key(void *video_context, void *processor,
                                                UINT stream_index, BOOL enable,
                                                float lower, float upper);
void virtio_wddm_dxvk_video_set_stream_stereo_format(void *video_context, void *processor,
                                                     UINT stream_index, BOOL enable,
                                                     UINT format, BOOL left_view_frame0,
                                                     BOOL right_view_frame0, UINT flip_mode,
                                                     int mono_offset);
void virtio_wddm_dxvk_video_set_stream_auto_processing_mode(void *video_context, void *processor,
                                                             UINT stream_index, BOOL enable);
void virtio_wddm_dxvk_video_set_stream_filter(void *video_context, void *processor,
                                              UINT stream_index, UINT filter, BOOL enable,
                                              int value);
void virtio_wddm_dxvk_video_set_stream_rotation(void *video_context, void *processor,
                                                UINT stream_index, BOOL enable, UINT rotation);

/* The actual blit: queues DXVK's video blit (CSC + scaling) on the internal
 * immediate context. Returns S_OK once the work is queued; GPU completion is
 * ordered by the same DXVK command stream as the app's other D3D11 work, and
 * present waits on the existing D3D11 fence (see dxgi.c). */
HRESULT virtio_wddm_dxvk_video_blt(void *video_context, void *processor, void *output_view,
                                   UINT output_frame, UINT stream_count,
                                   const VIRTIO_WDDM_VideoStream *streams);

/* P2-2b: read a byte range out of the application's compressed-bitstream
 * buffer (SubmitDecoderBuffers gives us a D3D11 buffer resource plus
 * DataOffset/DataSize, not a CPU pointer). Copies through a temporary staging
 * buffer, so it also works when the app created the buffer as
 * D3D11_USAGE_DEFAULT, where ID3D11DeviceContext::Map is not allowed.
 * `resource` is the ID3D11Resource * of the DDI resource
 * (VIRTIO_WDDM_Resource::base.pResource). Returns E_INVALIDARG for a resource
 * that is not a buffer or a range that overflows. */
HRESULT virtio_wddm_dxvk_video_read_buffer(void *d3d11_device, void *d3d11_context,
                                           void *resource, UINT offset, UINT size,
                                           void *dst);

typedef struct VIRTIO_WDDM_VideoReadRange {
    void *resource;
    UINT offset;
    UINT size;
    const void *data;
} VIRTIO_WDDM_VideoReadRange;

/* Expose synchronized input ranges. On success their data remains valid until
 * unmap_buffer_ranges is called with the returned mapping. */
HRESULT virtio_wddm_dxvk_video_map_buffer_ranges(
    void *d3d11_device, void *d3d11_context, VIRTIO_WDDM_VideoReadRange *ranges,
    UINT count, void **mapping);
void virtio_wddm_dxvk_video_unmap_buffer_ranges(void *d3d11_context, void *mapping);

typedef struct VIRTIO_WDDM_VideoUploadPool {
    void *textures[3];
    UINT next;
} VIRTIO_WDDM_VideoUploadPool;

void virtio_wddm_dxvk_video_release_upload_pool(VIRTIO_WDDM_VideoUploadPool *pool);

/* P-BATCH P010: write one decoded frame into the decoder output texture, in the
 * layout the texture declares. `fourcc` is the layout of `data`
 * (VM_FRAME_INFO::FourCC, i.e. V4L2's 'NV12' / 'P010') and must match the
 * texture's format: the DDI converts the frame before it gets here when the host
 * layout and the surface layout differ, so this call only stages pixels.
 *
 * The packed layout of both formats is the one vm_get_frame() returns: Y rows,
 * then the interleaved UV rows, `stride` bytes per row for both planes,
 * stride * height * 3 / 2 bytes total (for P010 a row is 2 bytes per sample,
 * width * 2 bytes, with the picture rows first and the chroma rows after
 * height * stride). DXVK's packImageData() walks the two planes in aspect order
 * and advances the source by height * SrcRowPitch between them, which is exactly
 * that split.
 *
 * The write goes through DXVK's ID3D11DeviceContext::UpdateSubresource, which
 * stages the pixels on the internal immediate context and copies them into the
 * texture's Vulkan image on the same queue as every other D3D11 command this
 * UMD issues. That keeps the frame ordered before the video-processor blit that
 * samples it without mapping the texture or taking an extra fence. Returns
 * E_INVALIDARG when the resource is not a 2D texture of `fourcc`'s format at
 * least width x height.
 *
 * P2-2j: `subresource` is D3D11CalcSubresource(MipSlice, ArraySlice, MipLevels)
 * of the decoder output view. A player allocates one texture with many array
 * slices (PotPlayer: 22) and selects a different slice per frame through
 * DecoderBeginFrame; writing slice 0 regardless leaves every other slice zeroed,
 * and a zeroed NV12 surface converts to a flat green (Y=0, U=V=0 -> RGB
 * 0,135,0). Passing the view's own subresource is therefore required. */
HRESULT virtio_wddm_dxvk_video_upload_frame(VIRTIO_WDDM_VideoUploadPool *pool, void *d3d11_context, void *resource,
                                            UINT subresource, const void *data,
                                            UINT width, UINT height, UINT stride,
                                            UINT fourcc);

/* OWNED-CAPTURE (2026-11-27): staging textures whose memory the video decoder
 * writes its pictures into.
 *
 * A D3D11_USAGE_STAGING texture in DXVK is no image at all: it is one buffer in
 * host-visible memory, and CopySubresourceRegion out of it is a buffer-to-image
 * copy on the GPU.  That memory is ordinary guest RAM (the guest GPU driver
 * backs every buffer with guest pages the host GPU imports), so it can be handed
 * to the media driver as the decoder's picture buffer: the host decodes into it
 * and the GPU copies from it, and no CPU ever touches the pixels.
 *
 * The layout has to be the decoder's: one plane, `height` rows of `width` bytes
 * of luma and then the interleaved chroma -- which is exactly how DXVK packs an
 * NV12 staging texture of width x height (`width` = the decoder's bytes per
 * row, `height` = its coded height).  create() checks what it cannot assume:
 * that a row is `width` bytes, that the memory starts on a 64 KiB boundary
 * (DXVK's page allocator, which also means the allocation is whole 64 KiB pages
 * and the decoder's page-rounded `sizeimage` cannot reach past it), and that
 * `sizeimage` fits.  A texture is mapped once, here, and never again: a later
 * Map could move it to other memory.
 *
 * A buffer may go back to the decoder only when the GPU has finished copying
 * out of it; idle() says so (without waiting, or after waiting). */
#define VIRTIO_WDDM_OWNED_MAX 32u
typedef struct VIRTIO_WDDM_VideoOwnedRing {
    void *textures[VIRTIO_WDDM_OWNED_MAX];              /* ID3D11Texture2D *, NV12 staging */
    unsigned long long addresses[VIRTIO_WDDM_OWNED_MAX]; /* where each texture's bytes are */
    UINT count;
    UINT width;   /* bytes per row */
    UINT height;  /* rows of luma */
    UINT length;  /* bytes of each buffer the decoder may write (page-rounded) */
} VIRTIO_WDDM_VideoOwnedRing;

HRESULT virtio_wddm_dxvk_video_owned_create(void *d3d11_device, void *d3d11_context,
                                            UINT width, UINT height, UINT sizeimage,
                                            UINT count, VIRTIO_WDDM_VideoOwnedRing *ring);
void virtio_wddm_dxvk_video_owned_destroy(VIRTIO_WDDM_VideoOwnedRing *ring);
/* Queue the GPU copy of the top-left width x height of buffer `index` into the
 * decoder output texture's subresource. */
HRESULT virtio_wddm_dxvk_video_owned_copy(const VIRTIO_WDDM_VideoOwnedRing *ring,
                                          void *d3d11_context, UINT index, void *resource,
                                          UINT subresource, UINT width, UINT height);
/* S_OK: the GPU is not using buffer `index` (any more).  S_FALSE: a copy out of
 * it is still pending and `wait_ms` was not enough (0 = only ask; pending
 * commands are flushed either way). */
HRESULT virtio_wddm_dxvk_video_owned_idle(const VIRTIO_WDDM_VideoOwnedRing *ring,
                                          void *d3d11_context, UINT index, UINT wait_ms);

/* P-BATCH P010: whether the internal DXVK device can create a 2D texture of
 * `format` (a DXGI_FORMAT). The DDI uses it to decide whether advertising P010
 * as a decode output surface is honest: DXVK maps DXGI_FORMAT_P010 to
 * VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16 and reports
 * D3D11_FORMAT_SUPPORT_TEXTURE2D only when the Vulkan device supports it, so on
 * a host without that format every client keeps NV12 instead of failing at
 * CreateTexture2D. CPU-side format lookup only: no GPU work, no allocation. */
HRESULT virtio_wddm_dxvk_video_format_supported(void *d3d11_device, UINT format,
                                                BOOL *supported);

/* P2-2J diag v3: read one subresource back through a staging copy and report
 * plane means (NV12 -> Y/U/V, P010 -> the same three in 10-bit code values,
 * B8G8R8A8 -> R/G/B). Read-only; used to prove that the frame really landed in
 * the subresource the video processor samples, and what the blit wrote into the
 * render target. Never fails a frame. */
HRESULT virtio_wddm_dxvk_video_tex_stats(void *d3d11_device, void *d3d11_context,
                                         void *resource, UINT subresource,
                                         double *mean_a, double *mean_b, double *mean_c,
                                         UINT *samples);

#ifdef __cplusplus
}
#endif
