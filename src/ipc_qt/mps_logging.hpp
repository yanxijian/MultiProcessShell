#ifndef __MPS_COMMON_MPS_LOGGING_H__
#define __MPS_COMMON_MPS_LOGGING_H__

// Phase 3 logging categories. Hosts can now filter shell diagnostics by
// category instead of listening to every qWarning:
//   mps.ipc     — frame / envelope / channel diagnostics
//   mps.session — session lifecycle, handshake, launch, client views
//   mps.embed   — native embedding (attach / style / tracking)
// The message TEXT of the pre-existing warnings is unchanged; only the
// category plumbing was added.

#include <QLoggingCategory>

#include <mps/mps_ipc_qt_export.hpp>

namespace mps::log
{
	[[nodiscard]] MPS_IPC_QT_EXPORT const QLoggingCategory& ipc();
	[[nodiscard]] MPS_IPC_QT_EXPORT const QLoggingCategory& session();
	[[nodiscard]] MPS_IPC_QT_EXPORT const QLoggingCategory& embed();
} // namespace mps::log

#endif // __MPS_COMMON_MPS_LOGGING_H__
