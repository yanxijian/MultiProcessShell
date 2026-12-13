#ifndef __MPS_CLIENT_CLIENT_APP_H__
#define __MPS_CLIENT_CLIENT_APP_H__

#include "content_view.hpp"
#include "envelope_channel.hpp"
#include "theme_scheme.hpp"

#include <QHash>
#include <QLocalSocket>
#include <QObject>
#include <QTimer>

#include <functional>
#include <memory>
#include <mps/mps_client_export.hpp>

namespace mps::client
{
	class MPS_CLIENT_EXPORT ClientApp final : public QObject
	{
		Q_OBJECT
	public:
		using AppearanceHandler = std::function<void(mps::theme::Scheme)>;

		ClientApp(QString endpoint, QString token, ContentViewFactory factory, bool enableHeartbeat = true, QObject* parent = nullptr);
		~ClientApp() override;
		void connectToHost();
		/// Optional: apply process-wide appearance (e.g. QTE) before any view exists.
		void setAppearanceHandler(AppearanceHandler handler)
		{
			m_appearanceHandler = std::move(handler);
		}
		void setAppName(QString name)
		{
			m_appName = std::move(name);
		}
		void setRequestNewContentViewMethod(QString method)
		{
			m_requestNewContentViewMethod = std::move(method);
		}
		/// Client → Host: fire-and-forget generic request (e.g. Volition's
		/// "volition.request_open"). Returns false when the channel is not ready or
		/// the send fails; the caller surfaces that once and must NOT fall back to
		/// a local equivalent — the Host owns the product decision.
		[[nodiscard]] bool requestHost(const QString& method, const QByteArray& params, qint64 sourceTabId);
		/// Optional: handle Host→Client Invoke methods other than theme.set.
		/// Return true if handled (fills payload or error). view may be null.
		using InvokeHandler =
			std::function<bool(ContentView* view, const QString& method, const QByteArray& params, QByteArray* payload, QString* error)>;
		void setInvokeHandler(InvokeHandler handler)
		{
			m_invokeHandler = std::move(handler);
		}

		/// Deferred Invoke completion (Phase A). The InvokeHandler signature is
		/// unchanged: while a handler runs it may call currentInvokeCorrelationId()
		/// and deferCurrentInvoke() to suppress the immediate InvokeResult. The
		/// response is sent later by completeDeferredInvoke(). Session death and the
		/// Host-side 30 s timeout still fail the pending Invoke as before.
		[[nodiscard]] QString currentInvokeCorrelationId() const
		{
			return m_currentInvokeCorrelationId;
		}
		/// Suppress the immediate InvokeResult for the Invoke being handled now.
		/// No-op outside a handler call.
		void deferCurrentInvoke();
		/// Send the deferred InvokeResult (ok) or RpcError (!ok). Unknown or
		/// already-completed correlation ids are a no-op.
		void completeDeferredInvoke(const QString& correlationId, bool ok, const QByteArray& payload, const QString& errorMessage);

	signals:
		void connectionReady();
		void connectionFailed(QString reason);

	private:
		void applyThemeScheme(mps::theme::Scheme scheme);
		void requestThemeFromHost(mps::theme::Scheme scheme, qint64 tabId);
		void onEnvelope(mps::ipc::EnvelopePtr env);
		/// Phase 1b close-query handling, deferred out of the socket's
		/// readyRead dispatch (queryClose() may run a modal prompt).
		void handleCloseQuery(qint64 tabId, const QString& correlationId);
		void sendHello();
		void sendHeartbeat();
		void startHeartbeatTimer();
		void stopHeartbeatTimer();
		void ensureMainWindowAddedSent();
		void createView(qint64 tabId, const QString& title);
		void closeView(qint64 tabId);
		void activateView(qint64 tabId);
		void failConnection(const QString& reason);

		QString m_endpoint;
		QString m_token;
		QString m_appName = QStringLiteral("client");
		QString m_requestNewContentViewMethod = QStringLiteral("demo.request_new_window");
		ContentViewFactory m_factory;
		AppearanceHandler m_appearanceHandler;
		InvokeHandler m_invokeHandler;
		bool m_enableHeartbeat = true;
		bool m_heartbeatArmed = false;
		bool m_connectionFailed = false;
		QLocalSocket* m_socket = nullptr;
		std::unique_ptr<mps::ipc::EnvelopeChannel> m_channel;
		QTimer* m_heartbeatTimer = nullptr;
		QTimer* m_handshakeTimer = nullptr;
		bool m_connectionReady = false;
		bool m_mainWindowAddedSent = false;
		QHash<qint64, ContentView*> m_views;
		ContentView* m_active = nullptr;

		/// Deferred Invoke bookkeeping. m_currentInvoke* are valid only while an
		/// InvokeHandler runs; m_deferredInvokes holds ids awaiting completion.
		struct DeferredInvoke
		{
			qint64 tabId = 0;
		};
		QString m_currentInvokeCorrelationId;
		qint64 m_currentInvokeTabId = 0;
		bool m_currentInvokeDeferred = false;
		/// Phase 1b reentry guard: true while a ContentView::queryClose() call
		/// is in flight (it may run a modal prompt with a nested event loop).
		/// A QueryClose envelope arriving in that window answers Deny without
		/// re-entering the product — the tab stays until the in-flight query
		/// resolves (and closes then if it answers Allow).
		bool m_queryCloseInFlight = false;
		QHash<QString, DeferredInvoke> m_deferredInvokes;
	};
} // namespace mps::client

#endif // __MPS_CLIENT_CLIENT_APP_H__
