/* vmedia_client.h - user-mode client for the DroidVM virtio-media driver.
 *
 * Thin CreateFile + DeviceIoControl wrapper around vmedia_abi.h.  The handle
 * is the driver's per-function symbolic link (\\.\VMediaDecoder or
 * \\.\VMediaEncoder); the device interface GUID in vmedia_abi.h is what an
 * application can use to discover the function before opening the link.
 *
 * Build (ARM64):  aarch64-w64-mingw32-clang -shared -DVMEDIA_CLIENT_BUILD ...
 * Link:           vmedia_client.lib / vmedia_client.dll (ARM64, cdecl).
 */
#ifndef VMEDIA_CLIENT_H
#define VMEDIA_CLIENT_H

#include <stdint.h>
#include "vmedia_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

#if defined(VMEDIA_CLIENT_STATIC)
/* Compiled into the D3D11 UMD (P2-2a): plain C linkage, no export/import
 * decoration. dllexport would add vm_* to the UMD's export table, and
 * dllimport would not link against an object file. */
#  define VM_CLIENT_API
#elif defined(VMEDIA_CLIENT_BUILD)
#  define VM_CLIENT_API __declspec(dllexport)
#else
#  define VM_CLIENT_API __declspec(dllimport)
#endif
#define VM_CALL __cdecl

/* Opaque session; one open handle + the driver session id. */
typedef struct _VM_SESSION VM_SESSION;

/* kind: 0 = decoder (\\.\VMediaDecoder), 1 = encoder (\\.\VMediaEncoder).
 * codec: VM_OPEN_CODEC_H264 (0), VM_OPEN_CODEC_VP9 (1) or VM_OPEN_CODEC_HEVC
 * (2) -- the coded format the host session is configured for.  The codec has to
 * be chosen at OPEN because the host decoder picks its backend from the V4L2
 * OUTPUT format the guest driver sets when it configures the session, and
 * VM_IOCTL_SEND_BITSTREAM carries no codec field.  VM_OPEN_CODEC_H264 keeps the
 * pre-VP9 behaviour, so an old driver that ignores the field keeps working for
 * H.264.
 * Returns NULL on failure; call vm_last_error() for the Win32 error. */
VM_CLIENT_API VM_SESSION * VM_CALL vm_open_codec(uint32_t kind, uint32_t codec,
                                                VM_OPEN_OUT *out);

/* vm_open(kind, out) == vm_open_codec(kind, VM_OPEN_CODEC_H264, out). */
VM_CLIENT_API VM_SESSION * VM_CALL vm_open(uint32_t kind, VM_OPEN_OUT *out);

/* Send one H.264 access unit.  `data`/`size` are copied into a single
 * METHOD_BUFFERED input: VM_SEND_IN_EX followed by the bytes, so the driver's
 * SESSION-OWNERSHIP check can tell this session's access units from a replaced
 * decoder's.  On a driver older than VMEDIA_SESSION_OWNERSHIP_MIN_VERSION the
 * first call falls back to the legacy VM_IOCTL_SEND_BITSTREAM (one extra failed
 * ioctl per session) and the session stays on the legacy path. */
VM_CLIENT_API int VM_CALL vm_send(VM_SESSION *session,
                                  const void *data, uint32_t size,
                                  uint32_t width, uint32_t height,
                                  uint32_t flags, VM_SEND_OUT *out);

/* PREPARE (2026-11-27): set the decoder session up for a coded size before the
 * first access unit exists -- formats, buffers, events and the stream start that
 * makes the host create its codec.  The first vm_send() used to do all of that
 * (86-122 ms measured), inside the client's first decode call.  Returns 1 when
 * the session is configured, 0 otherwise; an older driver does not know the
 * code (vm_last_error() == ERROR_INVALID_FUNCTION) and the first vm_send()
 * configures as before, so a failure here never has to be handled. */
VM_CLIENT_API int VM_CALL vm_prepare(VM_SESSION *session,
                                     uint32_t width, uint32_t height);

/* OWNED-CAPTURE (2026-11-27): the same, for a session whose picture buffers are
 * the caller's own memory (see VM_IOCTL_WAIT_FORMAT in vmedia_abi.h).  Only the
 * bitstream queue is set up; after the first vm_send(), vm_wait_format() answers
 * the layout and vm_attach_capture() hands the buffers over.  0 with
 * ERROR_INVALID_FUNCTION / ERROR_INVALID_PARAMETER from a driver that does not
 * know the flag: prepare the ordinary way instead. */
VM_CLIENT_API int VM_CALL vm_prepare_owned(VM_SESSION *session,
                                           uint32_t width, uint32_t height);
VM_CLIENT_API int VM_CALL vm_wait_format(VM_SESSION *session, VM_FORMAT_OUT *out,
                                         uint32_t timeout_ms);
VM_CLIENT_API int VM_CALL vm_attach_capture(VM_SESSION *session,
                                            const uint64_t *addresses, uint32_t count,
                                            uint32_t length, VM_ATTACH_OUT *out);

/* Block for one decoded NV12 frame and copy it into `nv12` (capacity bytes,
 * tight frame = stride * height * 3 / 2).  Fills `info` with width/height/
 * stride/size.  timeout_ms = 0 polls once.  Returns 1 on success. */
VM_CLIENT_API int VM_CALL vm_get_frame(VM_SESSION *session,
                                       void *nv12, uint32_t capacity,
                                       VM_FRAME_INFO *info, uint32_t timeout_ms);

/* P-BATCH ZEROCOPY: block for one decoded frame and return the capture
 * buffer's pool pages mapped into THIS process instead of a copy.  Fills `map`
 * (its first eight fields are a VM_FRAME_INFO) including UserVa/MappedLength,
 * and keeps the capture buffer checked out of the device.  The caller must call
 * vm_release_frame(session, map->Index) once it has uploaded the pixels; until
 * then the driver refuses another map.  Driver 1.0.0.18+ only: an older driver
 * answers ERROR_INVALID_FUNCTION and the caller falls back to vm_get_frame().
 * Returns 1 on success. */
VM_CLIENT_API int VM_CALL vm_map_frame(VM_SESSION *session,
                                       VM_FRAME_MAP *map, uint32_t timeout_ms);

/* P-BATCH ZEROCOPY: unmap the frame and give its capture buffer back to the
 * device.  `index` is VM_FRAME_MAP.Index (0xFFFFFFFF = whatever is mapped).
 * Returns 1 on success. */
VM_CLIENT_API int VM_CALL vm_release_frame(VM_SESSION *session, uint32_t index);

/* Close the driver session and the handle.  Safe on NULL. */
VM_CLIENT_API void VM_CALL vm_close(VM_SESSION *session);

/* P3-2: flush the session -- the driver drops the queued access units and
 * undelivered frames and opens a FRESH host session, so the decoder loses every
 * reference frame.  The next vm_send() must be an IDR that carries SPS/PPS.
 * Updates the session's driver session id.  Returns 1 on success. */
VM_CLIENT_API int VM_CALL vm_flush(VM_SESSION *session, VM_FLUSH_OUT *out);

/* Tag path requires driver .26 and a generation token; never falls back.
 * The caller correlates returned tag with its own outstanding job table. */
VM_CLIENT_API int VM_CALL vm_send_tag(VM_SESSION *session, const void *data, uint32_t size,
    uint32_t width, uint32_t height, uint32_t flags, uint64_t tag, VM_SEND_OUT *out);
VM_CLIENT_API int VM_CALL vm_get_frame_tag(VM_SESSION *session, void *pixels, uint32_t capacity,
    VM_FRAME_TAG_OUT *out, uint32_t timeout_ms);
VM_CLIENT_API int VM_CALL vm_map_frame_tag(VM_SESSION *session, VM_FRAME_MAP_TAG_OUT *out,
    uint32_t timeout_ms);

/* Encoder-only ABI v1. `config` is updated with the driver's negotiated layout.
 * `vm_encoder_queue_input` copies one NV12 payload behind its header. The caller
 * keeps ownership of the source sample; no user VA is retained after return.
 * `vm_encoder_get_packet` copies one coded packet and its metadata to caller
 * storage; `capacity` is packet payload capacity, excluding the metadata header.
 * Control sends either VM_IOCTL_ENC_DRAIN or VM_IOCTL_ENC_FLUSH. These IOCTLs may
 * return ERROR_NOT_SUPPORTED until the driver/host state machine implements them. */
VM_CLIENT_API int VM_CALL vm_encoder_configure(VM_SESSION *session, VM_ENCODER_CONFIG *config);
VM_CLIENT_API int VM_CALL vm_encoder_queue_input(VM_SESSION *session,
    const VM_ENCODER_INPUT *input, const void *nv12, uint32_t size);
VM_CLIENT_API int VM_CALL vm_encoder_get_packet(VM_SESSION *session,
    VM_ENCODER_PACKET_INFO *info, void *packet, uint32_t capacity, uint32_t timeout_ms);
/* In-place variants for per-frame use: no allocation or extra copy.
 * `buffer` holds a VM_ENCODER_INPUT header followed by `size` NV12 bytes; the
 * header is filled from `input`.  For packets, `buffer` receives the
 * VM_ENCODER_PACKET_INFO header followed by up to `capacity` payload bytes.
 * A packet larger than `capacity` fails with ERROR_INSUFFICIENT_BUFFER and
 * stays queued in the driver, so the caller can retry with a larger buffer. */
VM_CLIENT_API int VM_CALL vm_encoder_queue_input_inplace(VM_SESSION *session,
    const VM_ENCODER_INPUT *input, void *buffer, uint32_t size);
VM_CLIENT_API int VM_CALL vm_encoder_get_packet_inplace(VM_SESSION *session,
    void *buffer, uint32_t capacity, uint32_t timeout_ms);
/* ENCODER IN-PLACE: map the session's input slots (once, after configure),
 * reserve one for a frame, then commit it with vm_encoder_queue_input_slot
 * after writing the frame at map->Va[slot]. */
VM_CLIENT_API int VM_CALL vm_encoder_map_inputs(VM_SESSION *session, VM_ENCODER_INPUT_MAP *map);
VM_CLIENT_API int VM_CALL vm_encoder_acquire_input(VM_SESSION *session, uint32_t buffer_id,
                                                   uint32_t *slot);
/* Have the driver set `event` (auto-reset) on every device interrupt until
 * CLOSE; NULL clears it. Fails on drivers before
 * VMEDIA_ENCODER_NOTIFY_MIN_DRIVER_VERSION: keep polling then. */
VM_CLIENT_API int VM_CALL vm_encoder_set_notify(VM_SESSION *session, HANDLE event);
VM_CLIENT_API int VM_CALL vm_encoder_queue_input_slot(VM_SESSION *session,
                                                      const VM_ENCODER_INPUT *input);
VM_CLIENT_API int VM_CALL vm_encoder_control(VM_SESSION *session, uint32_t ioctl_code);
/* Driver .36+: synchronous backend bitrate SET; no cached success on failure. */
VM_CLIENT_API int VM_CALL vm_encoder_set_bitrate(VM_SESSION *session, uint32_t bitrate);

/* Last Win32 error (0 after a successful call). */
VM_CLIENT_API uint32_t VM_CALL vm_last_error(void);

/* Driver ABI version the client was compiled against (0x00010007). */
VM_CLIENT_API uint32_t VM_CALL vm_driver_version(void);

#ifdef __cplusplus
}
#endif

#endif /* VMEDIA_CLIENT_H */
