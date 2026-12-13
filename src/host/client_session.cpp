#include "client_session.hpp"

#include "envelope_builder.hpp"
#include "heartbeat_policy.hpp"
#include "mps_logging.hpp"
#include "mps_util.hpp"
#include "theme_scheme.hpp"

#include <QCoreApplication>
#include <QDateTime>
#include <QFileInfo>
#include <QHash>
#include <QLocalSocket>
#include <QPointer>
#include <QTimer>
#include <QVector>

namespace mps::host
{
	namespace
	{
		qint64 g_nextSessionId = 1;
	}

	bool isValidSessionTransition(SessionState from, SessionState to)
	{
		switch (from)
		{
		case SessionState::Connecting:
			return to == SessionState::Handshaking || to == SessionState::Dead;
		case SessionState::Handshaking:
			return to == SessionState::Ready || to == SessionState::Dead;
		case SessionState::Ready:
			return to == SessionState::Unhealthy || to == SessionState::Dead;
		case SessionState::Unhealthy:
			return to == SessionState::Ready || to == SessionState::Dead;
		case SessionState::Dead:
			return false; // Terminal: no transition out, never back to Ready.
		}
		return false;
	}

	ClientSession::ClientSession(int instanceIndex, QString endpoint, QString requestNewContentViewMethod, QObject* parent)
		: QObject(parent)
		, m_instanceIndex(instanceIndex)
		, m_sessionId(g_nextSessionId++)
		, m_endpoint(std::move(endpoint))
		, m_requestNewContentViewMethod(std::move(requestNewContentViewMethod))
	{
		if (m_requestNewContentViewMethod.isEmpty())
		{
			m_requestNewContentViewMethod = QStringLiteral("demo.request_new_window");
		}
	}

	ClientSession::~ClientSession()
	{
		failPendingInvokes(QStringLiteral("session destroyed"));
		stopHeartbeatWatch();
		if (m_process)
		{
			m_process->disconnect(this);
			m_process->kill();
			m_process->waitForFinished(1000);
		}
		if (m_socket)
		{
			m_socket->disconnect(this);
			m_socket->abort();
		}
	}

	void ClientSession::startClientProcess(const QString& clientExe, const QString& token)
	{
		m_expectedAuthToken = token;
		m_process = new QProcess(this);
		connect(m_process, &QProcess::finished, this,
				[this](int, QProcess::ExitStatus)
				{
					markDead();
				});
		connect(m_process, &QProcess::errorOccurred, this,
				[this](QProcess::ProcessError err)
				{
					qCWarning(mps::log::session, "Client process error %d: %s (exe=%s)", static_cast<int>(err),
							  qPrintable(m_process->errorString()), qPrintable(m_process->program()));
					if (err == QProcess::FailedToStart)
					{
						markDead();
					}
				});
		QStringList args;
		args << QStringLiteral("--from-host") << QStringLiteral("--endpoint=%1").arg(m_endpoint)
			 << QStringLiteral("--pipe-token=%1").arg(token) << QStringLiteral("--protocol=1");
		if (qEnvironmentVariableIsSet("MPS_CLIENT_NO_HEARTBEAT"))
		{
			args << QStringLiteral("--no-heartbeat");
		}
		const QFileInfo fi(clientExe);
		if (fi.exists())
		{
			m_process->setWorkingDirectory(fi.absolutePath());
		}
		m_process->setProgram(clientExe);
		m_process->setArguments(args);
		// Async start only: waitForStarted() on the GUI thread blocks the event loop so the
		// started notification never arrives (Create Client appears to do nothing).
		m_process->start();
	}

	void ClientSession::attachSocket(QLocalSocket* socket)
	{
		m_socket = socket;
		m_socket->setParent(this);
		m_channel = std::make_unique<mps::ipc::EnvelopeChannel>(m_socket, this);
		m_channel->setHandler(
			[this](mps::ipc::EnvelopePtr env)
			{
				onEnvelope(std::move(env));
			});
		connect(m_channel.get(), &mps::ipc::EnvelopeChannel::disconnected, this,
				[this]
				{
					markDead();
				});
		// Re-attach on an already Ready/Dead session is rejected by the table;
		// only a real Connecting -> Handshaking arms the Hello deadline.
		const bool enteredHandshaking = transitionTo(SessionState::Handshaking);
		if (!m_handshakeTimer)
		{
			m_handshakeTimer = new QTimer(this);
			m_handshakeTimer->setSingleShot(true);
			m_handshakeTimer->setInterval(5000);
			connect(m_handshakeTimer, &QTimer::timeout, this, &ClientSession::onHandshakeTimeout);
		}
		if (enteredHandshaking)
		{
			m_handshakeTimer->start();
		}
	}

	bool ClientSession::transitionTo(SessionState next)
	{
		if (!isValidSessionTransition(m_state, next))
		{
			return false;
		}
		m_state = next;
		return true;
	}

	void ClientSession::onHandshakeTimeout()
	{
		if (m_state == SessionState::Handshaking)
		{
			qCWarning(mps::log::session, "ClientSession %lld: Hello timeout", static_cast<long long>(m_sessionId));
			markDead();
		}
	}

	void ClientSession::markDead()
	{
		if (!transitionTo(SessionState::Dead))
		{
			return;
		}
		if (m_handshakeTimer)
		{
			m_handshakeTimer->stop();
		}
		stopHeartbeatWatch();
		failPendingInvokes(QStringLiteral("client disconnected"));
		emit sessionDead(this);
	}

	void ClientSession::failPendingInvokes(const QString& reason)
	{
		if (m_invokeWatch)
		{
			m_invokeWatch->stop();
		}
		if (m_invokeCallbacks.isEmpty())
		{
			return;
		}
		QHash<QString, PendingInvoke> callbacks = std::move(m_invokeCallbacks);
		m_invokeCallbacks.clear();
		for (auto it = callbacks.begin(); it != callbacks.end(); ++it)
		{
			PendingInvoke pending = std::move(it.value());
			if (!pending.callback)
			{
				continue;
			}
			// markDead() can run inside EnvelopeChannel::onReadyRead. Defer the
			// caller's rollback so it cannot re-enter the session/socket stack.
			if (auto* app = QCoreApplication::instance())
			{
				QMetaObject::invokeMethod(
					app,
					[callback = std::move(pending.callback), reason]()
					{
						callback(false, {}, reason);
					},
					Qt::QueuedConnection);
			}
			else
			{
				pending.callback(false, {}, reason);
			}
		}
	}

	void ClientSession::ensureInvokeWatch()
	{
		if (!m_invokeWatch)
		{
			m_invokeWatch = new QTimer(this);
			m_invokeWatch->setInterval(250);
			connect(m_invokeWatch, &QTimer::timeout, this, &ClientSession::onInvokeWatchTick);
		}
		if (!m_invokeWatch->isActive())
		{
			m_invokeWatch->start();
		}
	}

	void ClientSession::onInvokeWatchTick()
	{
		if (m_invokeCallbacks.isEmpty())
		{
			m_invokeWatch->stop();
			return;
		}
		const qint64 now = QDateTime::currentMSecsSinceEpoch();
		QVector<PendingInvoke> expired;
		for (auto it = m_invokeCallbacks.begin(); it != m_invokeCallbacks.end();)
		{
			if (now >= it.value().deadlineMs)
			{
				expired.push_back(std::move(it.value()));
				it = m_invokeCallbacks.erase(it);
			}
			else
			{
				++it;
			}
		}
		if (m_invokeCallbacks.isEmpty())
		{
			m_invokeWatch->stop();
		}
		const QPointer<ClientSession> self(this);
		for (PendingInvoke& pending : expired)
		{
			if (!self || !pending.callback)
			{
				break;
			}
			pending.callback(false, {},
							 QStringLiteral("invoke timed out: %1").arg(pending.method.isEmpty() ? QStringLiteral("?") : pending.method));
		}
	}

	void ClientSession::terminateProcess()
	{
		if (m_state == SessionState::Dead)
		{
			return;
		}
		if (m_process)
		{
			m_process->kill();
		}
		else
		{
			markDead();
		}
	}

	void ClientSession::noteHeartbeat()
	{
		m_lastHeartbeatMs = QDateTime::currentMSecsSinceEpoch();
		if (transitionTo(SessionState::Ready))
		{
			emit sessionHealthy(this);
		}
	}

	void ClientSession::startHeartbeatWatch()
	{
		if (!m_heartbeatNegotiated || m_state == SessionState::Dead)
		{
			return;
		}
		if (!m_heartbeatWatch)
		{
			m_heartbeatWatch = new QTimer(this);
			m_heartbeatWatch->setInterval(static_cast<int>(mps::ipc::kHeartbeatWatchTickMs));
			connect(m_heartbeatWatch, &QTimer::timeout, this, &ClientSession::onHeartbeatWatchTick);
		}
		m_lastHeartbeatMs = QDateTime::currentMSecsSinceEpoch();
		m_heartbeatWatch->start();
	}

	void ClientSession::stopHeartbeatWatch()
	{
		if (m_heartbeatWatch)
		{
			m_heartbeatWatch->stop();
		}
	}

	void ClientSession::onHeartbeatWatchTick()
	{
		if (m_state != SessionState::Ready || !m_heartbeatNegotiated)
		{
			return;
		}
		const qint64 now = QDateTime::currentMSecsSinceEpoch();
		if (mps::ipc::isHeartbeatTimedOut(m_lastHeartbeatMs, now))
		{
			if (transitionTo(SessionState::Unhealthy))
			{
				emit sessionUnhealthy(this);
			}
		}
	}

	void ClientSession::sendHelloAck()
	{
		auto env = mps::ipc::makeEnvelope(1, mps::ipc::newCorrelationId(), shell::ipc::v1::DIR_EVT, QDateTime::currentMSecsSinceEpoch());
		auto* ack = env->mutable_hello_ack();
		ack->set_protocol(1);
		ack->set_session_id(QString::number(m_sessionId).toStdString());
		auto* caps = ack->mutable_host_caps();
		caps->set_embed(shell::ipc::v1::EMBED_HWND);
		caps->set_tab_drag(true);
		caps->set_heartbeat(true);
		caps->set_invoke(true);
		caps->set_multi_tab(true);
		MPS_IGNORE_RESULT(m_channel->send(env));
		if (m_heartbeatNegotiated)
		{
			startHeartbeatWatch();
		}
	}

	void ClientSession::requestCreateContentView(qint64 tabId, const QString& title)
	{
		if (m_state == SessionState::Dead || !m_channel)
		{
			return;
		}
		m_pendingTabs.push_back(tabId);
		auto env = mps::ipc::makeEnvelope(1, mps::ipc::newCorrelationId(), shell::ipc::v1::DIR_REQ, QDateTime::currentMSecsSinceEpoch(),
										  m_sessionId, tabId);
		env->mutable_create_sub_window()->set_title(title.toStdString());
		MPS_IGNORE_RESULT(m_channel->send(env));
	}

	void ClientSession::requestActivate(qint64 tabId)
	{
		if (m_state == SessionState::Dead || !m_channel)
		{
			return;
		}
		auto env = mps::ipc::makeEnvelope(1, mps::ipc::newCorrelationId(), shell::ipc::v1::DIR_EVT, QDateTime::currentMSecsSinceEpoch(),
										  m_sessionId, tabId);
		env->mutable_active_sub_window();
		MPS_IGNORE_RESULT(m_channel->send(env));
	}

	void ClientSession::requestClose(qint64 tabId)
	{
		if (m_state == SessionState::Dead || !m_channel)
		{
			return;
		}
		auto env = mps::ipc::makeEnvelope(1, mps::ipc::newCorrelationId(), shell::ipc::v1::DIR_REQ, QDateTime::currentMSecsSinceEpoch(),
										  m_sessionId, tabId);
		env->mutable_query_close_sub_window();
		MPS_IGNORE_RESULT(m_channel->send(env));
	}

	void ClientSession::notifyReattachment(qint64 shellId)
	{
		if (m_state == SessionState::Dead || !m_channel)
		{
			return;
		}
		auto env = mps::ipc::makeEnvelope(1, mps::ipc::newCorrelationId(), shell::ipc::v1::DIR_EVT, QDateTime::currentMSecsSinceEpoch(),
										  m_sessionId);
		env->mutable_notify_main_window_reattachment()->set_host_shell_id(shellId);
		MPS_IGNORE_RESULT(m_channel->send(env));
	}

	void ClientSession::setDragSuppress(bool on)
	{
		if (m_state == SessionState::Dead || !m_channel)
		{
			return;
		}
		auto env = mps::ipc::makeEnvelope(1, mps::ipc::newCorrelationId(), shell::ipc::v1::DIR_EVT, QDateTime::currentMSecsSinceEpoch(),
										  m_sessionId);
		env->mutable_set_drag_suppress()->set_suppress(on);
		MPS_IGNORE_RESULT(m_channel->send(env));
	}

	void ClientSession::pushThemeScheme(const QByteArray& params)
	{
		if (m_state == SessionState::Dead || !m_channel)
		{
			return;
		}
		auto env = mps::ipc::makeEnvelope(1, mps::ipc::newCorrelationId(), shell::ipc::v1::DIR_REQ, QDateTime::currentMSecsSinceEpoch(),
										  m_sessionId);
		env->mutable_invoke()->set_method("theme.set");
		env->mutable_invoke()->set_params(params.constData(), static_cast<int>(params.size()));
		MPS_IGNORE_RESULT(m_channel->send(env));
	}

	void ClientSession::sendInvoke(const QString& method, const QByteArray& params, qint64 tabId, InvokeCallback callback)
	{
		if (m_state == SessionState::Dead || !m_channel || method.isEmpty())
		{
			if (callback)
			{
				callback(false, {}, QStringLiteral("client not available"));
			}
			return;
		}
		auto env = mps::ipc::makeEnvelope(1, mps::ipc::newCorrelationId(), shell::ipc::v1::DIR_REQ, QDateTime::currentMSecsSinceEpoch(),
										  m_sessionId, tabId);
		env->mutable_invoke()->set_method(method.toStdString());
		env->mutable_invoke()->set_params(params.constData(), static_cast<int>(params.size()));
		const QString correlationId = QString::fromStdString(env->id());
		if (callback)
		{
			m_invokeCallbacks.insert(correlationId,
									 PendingInvoke{std::move(callback), QDateTime::currentMSecsSinceEpoch() + m_invokeTimeoutMs, method});
			ensureInvokeWatch();
		}
		if (!m_channel->send(env))
		{
			auto it = m_invokeCallbacks.find(correlationId);
			if (it != m_invokeCallbacks.end())
			{
				PendingInvoke failed = std::move(it.value());
				m_invokeCallbacks.erase(it);
				if (m_invokeCallbacks.isEmpty() && m_invokeWatch)
				{
					m_invokeWatch->stop();
				}
				if (failed.callback)
				{
					failed.callback(false, {}, QStringLiteral("send failed"));
				}
			}
		}
	}

	void ClientSession::onEnvelope(mps::ipc::EnvelopePtr env)
	{
		if (!env)
		{
			return;
		}
		// Dead is terminal: nothing is processed after death — not even Hello
		// (no HelloAck, no sessionHelloOk) and not MainWindowAdded (no
		// sessionReady). The socket may still deliver buffered envelopes.
		if (m_state == SessionState::Dead)
		{
			return;
		}
		// Hello is accepted only while handshaking. The transition result is
		// checked: a rejected transition aborts before any Ack or signal.
		if (env->has_hello() && m_state == SessionState::Handshaking)
		{
			if (QString::fromStdString(env->hello().auth_token()) != m_expectedAuthToken)
			{
				qCWarning(mps::log::session, "ClientSession %lld: invalid Hello token", static_cast<long long>(m_sessionId));
				markDead();
				return;
			}
			if (!transitionTo(SessionState::Ready))
			{
				return;
			}
			if (m_handshakeTimer)
			{
				m_handshakeTimer->stop();
			}
			m_heartbeatNegotiated = env->hello().caps().heartbeat();
			sendHelloAck();
			emit sessionHelloOk(this);
			return;
		}
		// Nothing but Hello is trusted before the token check. Previously a local
		// process could attach to a half-open session and drive embedding with
		// MainWindowAdded/SubWindowAdded before authenticating.
		if (m_state == SessionState::Connecting || m_state == SessionState::Handshaking)
		{
			qCWarning(mps::log::session, "ClientSession %lld: message before Hello, closing", static_cast<long long>(m_sessionId));
			markDead();
			return;
		}
		if (env->has_invoke_result() || env->has_error())
		{
			const QString correlationId = QString::fromStdString(env->id());
			auto it = m_invokeCallbacks.find(correlationId);
			if (it != m_invokeCallbacks.end())
			{
				InvokeCallback callback = std::move(it.value().callback);
				m_invokeCallbacks.erase(it);
				if (m_invokeCallbacks.isEmpty() && m_invokeWatch)
				{
					m_invokeWatch->stop();
				}
				if (!callback)
				{
					return;
				}
				if (env->has_invoke_result())
				{
					const std::string& payload = env->invoke_result().payload();
					callback(true, QByteArray(payload.data(), static_cast<int>(payload.size())), {});
				}
				else
				{
					callback(false, {}, QString::fromStdString(env->error().message()));
				}
				return;
			}
		}
		if (env->has_main_window_added())
		{
			m_embedRootWid = static_cast<quintptr>(env->main_window_added().wid());
			m_embedRootSeen = true;
			emit sessionReady(this);
			return;
		}
		if (env->has_sub_window_added())
		{
			qint64 tabId = env->tab_id();
			if (tabId == 0 && !m_pendingTabs.isEmpty())
			{
				tabId = m_pendingTabs.takeFirst();
			}
			else if (!m_pendingTabs.isEmpty() && m_pendingTabs.front() == tabId)
			{
				m_pendingTabs.pop_front();
			}
			quintptr wid = static_cast<quintptr>(env->sub_window_added().wid());
			if (wid == 0)
			{
				wid = m_embedRootWid;
			}
			const QString title = QString::fromStdString(env->sub_window_added().title());
			emit contentViewReady(this, tabId, title, wid);
			return;
		}
		if (env->has_sub_window_removed())
		{
			const qint64 tabId = env->tab_id();
			emit contentViewClosed(this, tabId);
			return;
		}
		if (env->has_query_close_sub_window_result())
		{
			// Accept → tear down Host tab immediately; SubWindowRemoved is idempotent backup.
			if (env->query_close_sub_window_result().accept())
			{
				const qint64 tabId = env->tab_id();
				emit contentViewClosed(this, tabId);
			}
			return;
		}
		if (env->has_invoke())
		{
			// Client asks Host to create another window in this session.
			if (QString::fromStdString(env->invoke().method()) == m_requestNewContentViewMethod)
			{
				emit createContentViewRequested(this, env->tab_id());
				auto res = mps::ipc::makeResponse(1, env->id(), QDateTime::currentMSecsSinceEpoch());
				res->mutable_invoke_result()->set_payload("ok");
				MPS_IGNORE_RESULT(m_channel->send(res));
				return;
			}
			if (env->invoke().method() == "theme.set")
			{
				const QByteArray params = QByteArray::fromStdString(env->invoke().params());
				mps::theme::Scheme scheme = mps::theme::Scheme::Light;
				if (!mps::theme::fromParams(params, &scheme))
				{
					auto res = mps::ipc::makeResponse(1, env->id(), QDateTime::currentMSecsSinceEpoch());
					auto* err = res->mutable_error();
					err->set_code(shell::ipc::v1::ERROR_PROTOCOL);
					err->set_message("theme.set params must be light, dark, hc or system");
					MPS_IGNORE_RESULT(m_channel->send(res));
					return;
				}
				emit themeSetRequested(this, scheme);
				const QByteArray wire = mps::theme::toParams(scheme);
				auto res = mps::ipc::makeResponse(1, env->id(), QDateTime::currentMSecsSinceEpoch());
				res->mutable_invoke_result()->set_payload(wire.constData(), static_cast<int>(wire.size()));
				MPS_IGNORE_RESULT(m_channel->send(res));
				return;
			}
			if (env->invoke().method() == "shell.set_tab_title")
			{
				const qint64 tabId = env->tab_id();
				const QString title = QString::fromUtf8(env->invoke().params().data(), static_cast<int>(env->invoke().params().size()));
				if (tabId == 0 || title.isEmpty())
				{
					auto res = mps::ipc::makeResponse(1, env->id(), QDateTime::currentMSecsSinceEpoch());
					auto* err = res->mutable_error();
					err->set_code(shell::ipc::v1::ERROR_PROTOCOL);
					err->set_message("shell.set_tab_title requires tab_id and non-empty UTF-8 title");
					MPS_IGNORE_RESULT(m_channel->send(res));
					return;
				}
				emit tabTitleChanged(this, tabId, title);
				auto res = mps::ipc::makeResponse(1, env->id(), QDateTime::currentMSecsSinceEpoch());
				res->mutable_invoke_result()->set_payload("ok");
				MPS_IGNORE_RESULT(m_channel->send(res));
				return;
			}
			if (m_hostRequestHandler)
			{
				const qint64 tabId = env->tab_id();
				const QString method = QString::fromStdString(env->invoke().method());
				const QByteArray params = QByteArray::fromStdString(env->invoke().params());
				const std::string requestId = env->id();
				// Defer out of the socket's readyRead dispatch: the product handler
				// may run a modal dialog (same reason QueryClose is deferred). The
				// reply is sent from the queued call, one event-loop turn later.
				QMetaObject::invokeMethod(
					this,
					[this, tabId, method, params, requestId]()
					{
						QString error;
						bool handled = false;
						if (m_hostRequestHandler)
						{
							handled = m_hostRequestHandler(this, tabId, method, params, &error);
						}
						if (!m_channel)
						{
							return;
						}
						if (handled)
						{
							auto res = mps::ipc::makeResponse(1, requestId, QDateTime::currentMSecsSinceEpoch());
							res->mutable_invoke_result()->set_payload("ok");
							MPS_IGNORE_RESULT(m_channel->send(res));
							return;
						}
						if (!error.isEmpty())
						{
							auto res = mps::ipc::makeResponse(1, requestId, QDateTime::currentMSecsSinceEpoch());
							auto* err = res->mutable_error();
							err->set_code(shell::ipc::v1::ERROR_PROTOCOL);
							err->set_message(error.toStdString());
							MPS_IGNORE_RESULT(m_channel->send(res));
							return;
						}
						auto res = mps::ipc::makeResponse(1, requestId, QDateTime::currentMSecsSinceEpoch());
						auto* err = res->mutable_error();
						err->set_code(shell::ipc::v1::ERROR_UNIMPLEMENTED);
						err->set_message("Invoke method not implemented");
						MPS_IGNORE_RESULT(m_channel->send(res));
					},
					Qt::QueuedConnection);
				return;
			}
			auto res = mps::ipc::makeResponse(1, env->id(), QDateTime::currentMSecsSinceEpoch());
			auto* err = res->mutable_error();
			err->set_code(shell::ipc::v1::ERROR_UNIMPLEMENTED);
			err->set_message("Invoke method not implemented");
			MPS_IGNORE_RESULT(m_channel->send(res));
			return;
		}
		if (env->has_heartbeat())
		{
			if (m_heartbeatNegotiated)
			{
				noteHeartbeat();
			}
			return;
		}
	}
} // namespace mps::host
