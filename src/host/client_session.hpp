#ifndef __MPS_HOST_CLIENT_SESSION_H__
#define __MPS_HOST_CLIENT_SESSION_H__

#include "envelope_channel.hpp"
#include "tab_info.hpp"
#include "theme_scheme.hpp"

#include <QByteArray>
#include <QHash>
#include <QLocalSocket>
#include <QObject>
#include <QProcess>
#include <QTimer>

#include <functional>
#include <memory>
#include <mps/mps_host_export.hpp>

namespace mps::host
{
	class ShellWindow;

	/// Session lifecycle (Phase 1a). Replaces the four booleans
	/// (m_helloSeen / m_ready / m_dead / m_unhealthy) that could express
	/// impossible combinations (e.g. dead + ready).
	///
	///   Connecting  -> constructed, socket/process not attached yet
	///   Handshaking -> socket attached, waiting for Hello (5 s timer)
	///   Ready       -> Hello accepted; channel usable
	///   Unhealthy   -> heartbeat timeout while Ready (recoverable)
	///   Dead        -> terminal; never returns to Ready
	enum class SessionState
	{
		Connecting = 0,
		Handshaking = 1,
		Ready = 2,
		Unhealthy = 3,
		Dead = 4,
	};

	/// True when a tab whose Client is in this state may still be migrated
	/// (SetParent'd) across shells. Unhealthy/Dead must not be reparented: the
	/// Client's UI thread is hung/dead and a synchronous SetParent could block
	/// the Host thread.
	[[nodiscard]] inline bool canMigrateTab(SessionState state)
	{
		return state != SessionState::Unhealthy && state != SessionState::Dead;
	}

	/// Pure transition table (unit-testable without a live session).
	/// Allowed: Connecting -> Handshaking/Dead; Handshaking -> Ready/Dead;
	/// Ready -> Unhealthy/Dead; Unhealthy -> Ready/Dead; Dead -> nothing.
	[[nodiscard]] MPS_HOST_EXPORT bool isValidSessionTransition(SessionState from, SessionState to);

	class MPS_HOST_EXPORT ClientSession final : public QObject
	{
		Q_OBJECT
	public:
		ClientSession(int instanceIndex, QString endpoint, QString requestNewContentViewMethod = QStringLiteral("demo.request_new_window"),
					  QObject* parent = nullptr);
		~ClientSession() override;

		[[nodiscard]] int instanceIndex() const
		{
			return m_instanceIndex;
		}
		[[nodiscard]] qint64 sessionId() const
		{
			return m_sessionId;
		}
		[[nodiscard]] SessionState state() const
		{
			return m_state;
		}
		/// True once the Client's main window has reported itself (MainWindowAdded).
		/// Named distinctly from SessionState::Ready, which means "Hello accepted";
		/// a session can be Ready but still waiting for the embed root to appear.
		[[nodiscard]] bool embedRootSeen() const
		{
			return m_embedRootSeen;
		}
		[[nodiscard]] mps::ipc::EnvelopeChannel* channel()
		{
			return m_channel.get();
		}

		void startClientProcess(const QString& clientExe, const QString& token);
		void attachSocket(QLocalSocket* socket);
		void requestCreateContentView(qint64 tabId, const QString& title);
		void requestActivate(qint64 tabId);
		void requestClose(qint64 tabId);
		void notifyReattachment(qint64 shellId);
		void setDragSuppress(bool on);
		/// Host → Client: push global ColorScheme ("light" / "dark").
		void pushThemeScheme(const QByteArray& params);
		/// Host → Client: opaque Invoke (e.g. Volition open_document).
		/// The optional callback fires exactly once on InvokeResult / RpcError /
		/// session death, so callers can roll back optimistic UI state.
		using InvokeCallback = std::function<void(bool ok, const QByteArray& payload, const QString& error)>;
		void sendInvoke(const QString& method, const QByteArray& params, qint64 tabId = 0, InvokeCallback callback = {});
		/// Client → Host generic request handler. Invoked on a later event-loop turn,
		/// never on the socket readyRead stack (it may run a modal dialog). Return
		/// true to answer invoke_result("ok"); false with a non-empty error to answer
		/// RpcError; false with an empty error to fall through to ERROR_UNIMPLEMENTED.
		using HostRequestHandler = std::function<bool(ClientSession* session, qint64 sourceTabId, const QString& method,
													  const QByteArray& params, QString* error)>;
		void setHostRequestHandler(HostRequestHandler handler)
		{
			m_hostRequestHandler = std::move(handler);
		}
		/// Deadline for an Invoke whose Client never answers (default 30 s).
		/// Mainly for tests / hosts that need faster failure feedback.
		void setInvokeTimeoutMs(int ms)
		{
			m_invokeTimeoutMs = ms > 0 ? ms : 1;
		}
		[[nodiscard]] bool isDead() const
		{
			return m_state == SessionState::Dead;
		}
		[[nodiscard]] bool helloSeen() const
		{
			return m_state == SessionState::Ready || m_state == SessionState::Unhealthy;
		}
		[[nodiscard]] bool isUnhealthy() const
		{
			return m_state == SessionState::Unhealthy;
		}
		/// User-confirmed kill of the Client process (M6). Existing sessionDead path cleans tabs.
		void terminateProcess();

	signals:
		void sessionHelloOk(ClientSession* self);
		void sessionReady(ClientSession* self);
		void contentViewReady(ClientSession* self, qint64 tabId, QString title, quintptr wid);
		void contentViewClosed(ClientSession* self, qint64 tabId);
		void sessionDead(ClientSession* self);
		void sessionUnhealthy(ClientSession* self);
		void sessionHealthy(ClientSession* self);
		void createContentViewRequested(ClientSession* self, qint64 sourceTabId);
		/// Validated C→H theme.set (wire scheme already parsed).
		void themeSetRequested(ClientSession* self, mps::theme::Scheme scheme);
		/// Client → Host: update Host tab label for tabId.
		void tabTitleChanged(ClientSession* self, qint64 tabId, QString title);

	private:
		void onEnvelope(mps::ipc::EnvelopePtr env);
		void sendHelloAck();
		void markDead();
		/// Apply a lifecycle transition; returns false (and changes nothing)
		/// when the table rejects it. Dead is terminal.
		[[nodiscard]] bool transitionTo(SessionState next);
		void noteHeartbeat();
		void startHeartbeatWatch();
		void stopHeartbeatWatch();
		void onHeartbeatWatchTick();
		void onHandshakeTimeout();
		void failPendingInvokes(const QString& reason);
		void ensureInvokeWatch();
		void onInvokeWatchTick();

		struct PendingInvoke
		{
			InvokeCallback callback;
			qint64 deadlineMs = 0;
			QString method;
		};

		int m_instanceIndex = 0;
		qint64 m_sessionId = 0;
		QString m_endpoint;
		QString m_requestNewContentViewMethod;
		QString m_expectedAuthToken;
		/// Lifecycle state (see SessionState). Owns hello / dead / unhealthy.
		SessionState m_state = SessionState::Connecting;
		/// Content surface established (MainWindowAdded). Orthogonal marker
		/// feeding embedRootSeen() / sessionReady; not part of the lifecycle enum.
		bool m_embedRootSeen = false;
		bool m_heartbeatNegotiated = false;
		qint64 m_lastHeartbeatMs = 0;
		QTimer* m_heartbeatWatch = nullptr;
		QTimer* m_handshakeTimer = nullptr;
		QProcess* m_process = nullptr;
		QLocalSocket* m_socket = nullptr;
		std::unique_ptr<mps::ipc::EnvelopeChannel> m_channel;
		QHash<QString, PendingInvoke> m_invokeCallbacks;
		/// Client → Host generic request handler (see setHostRequestHandler).
		HostRequestHandler m_hostRequestHandler;
		QTimer* m_invokeWatch = nullptr;
		int m_invokeTimeoutMs = 30000;
		// pending CreateSubWindow (proto) / ContentView tab ids awaiting SubWindowAdded (same order)
		QList<qint64> m_pendingTabs;
		quintptr m_embedRootWid = 0;
	};
} // namespace mps::host

#endif // __MPS_HOST_CLIENT_SESSION_H__
