/* P5 colour reconstruction only; AVFoundation owns display adaptation. */
#ifndef MP_AVFOUNDATION_PQ_H
#define MP_AVFOUNDATION_PQ_H

#include <CoreVideo/CoreVideo.h>
#include <libavutil/dovi_meta.h>
#include <libplacebo/colorspace.h>
#include <libplacebo/log.h>

CFTypeRef avfoundation_copy_attachment(CVBufferRef buffer, CFStringRef key)
    CF_RETURNS_RETAINED;

struct avfoundation_pq;
struct avfoundation_pq *avfoundation_pq_create(pl_log log);
void avfoundation_pq_destroy(struct avfoundation_pq **context);

// Returns a retained, pooled x420 buffer, or NULL on failure. No CPU readback.
// GPU writes are complete on return. Input and metadata are never modified.
// On NULL, kCVReturnWouldExceedAllocationThreshold reports temporary pool
// pressure, not a failed conversion contract. status may be NULL.
CVPixelBufferRef avfoundation_pq_render(struct avfoundation_pq *context,
    CVPixelBufferRef source, const AVDOVIMetadata *metadata,
    enum pl_chroma_location chroma, CVReturn *status);

#endif
