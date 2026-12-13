#ifndef __MPS_UTIL_H__
#define __MPS_UTIL_H__

// Discard the result of @p expr, marking that ignoring a [[nodiscard]] return
// is intentional (e.g. fire-and-forget EnvelopeChannel::send()).
#define MPS_IGNORE_RESULT(expr) ((void)(expr))

#endif // __MPS_UTIL_H__
