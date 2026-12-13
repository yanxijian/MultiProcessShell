// Phase 0 lock: framework-reserved Invoke methods never reach the product
// InvokeHandler. The reserved names today:
//
//   "theme.set"            Host -> Client (ClientApp::onEnvelope intercepts
//                          before m_invokeHandler; see client_app.hpp: the
//                          handler contract is "methods other than theme.set")
//                          and Client -> Host (ClientSession emits
//                          themeSetRequested instead of surfacing it).
//   "shell.set_tab_title"  Client -> Host (ClientSession handles it and emits
//                          tabTitleChanged; the Client sends it through the
//                          framework channel via ContentView::onRequestTabTitle,
//                          not through any product handler).
//
// The tests drive real QLocalSocket pairs (loopback, no QProcess, no real
// client executable): a QLocalServer stands in for the peer side and
// envelopes are exchanged through mps::ipc::EnvelopeChannel.
//
// Known gap (reported, not fixed in Phase 0): a Host->Client Invoke envelope
// carrying "shell.set_tab_title" would currently fall through to the product
// handler — that direction does not occur in the protocol. The source doc
// "四大项目-各库自身成熟化" (cjk-ok: quoted doc title) describes
// ClientApp::onEnvelope as intercepting both names; at the current main it
// intercepts only theme.set.
#include "client_app.hpp"
#include "client_session.hpp"
#include "content_view.hpp"
#include "envelope_builder.hpp"
#include "envelope_channel.hpp"
#include "mps_util.hpp"
#include "theme_scheme.hpp"

#include <QApplication>
#include <QDateTime>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QLocalServer>
#include <QLocalSocket>
#include <QObject>
#include <QString>
#include <QTimer>
#include <QVector>

#include <atomic>
#include <functional>
#include <gtest/gtest.h>
#include <utility>

namespace
{
	QApplication* ensureApp()
	{
		return qobject_cast<QApplication*>(QCoreApplication::instance());
	}

	bool waitUntil(const std::function<bool()>& predicate, int timeoutMs = 3000)
	{
		QElapsedTimer timer;
		timer.start();
		while (!predicate())
		{
			if (timer.elapsed() > timeoutMs)
			{
				return false;
			}
			QEventLoop loop;
			QTimer::singleShot(10, &loop, &QEventLoop::quit);
			loop.exec();
		}
		return true;
	}

	// Minimal ContentView: one plain QWidget per tab.
	class StubView final : public mps::client::ContentView
	{
	public:
		explicit StubView(qint64 tabId)
			: m_tabId(tabId)
			, m_widget(new QWidget)
		{
		}

		~StubView() override
		{
			m_widget->deleteLater();
		}

		[[nodiscard]] QWidget* widget() override
		{
			return m_widget;
		}

		[[nodiscard]] qint64 tabId() const override
		{
			return m_tabId;
		}

		// Expose the protected framework callback for the test to drive the
		// product-side "rename this tab" action without touching wiring.
		[[nodiscard]] bool hasTabTitleCallback() const
		{
			return static_cast<bool>(onRequestTabTitle);
		}
		void requestTabTitle(const QString& title)
		{
			if (onRequestTabTitle)
			{
				onRequestTabTitle(title);
			}
		}

	private:
		qint64 m_tabId = 0;
		QWidget* m_widget = nullptr;
	};

	struct RxEnvelope
	{
		QString method;
		QByteArray params;
		qint64 tabId = 0;
		bool hasInvoke = false;
		bool hasInvokeResult = false;
		bool hasError = false;
		QString errorMessage;
	};

	// Collects envelopes arriving on one side of the loopback pair.
	class Sink final : public QObject
	{
	public:
		explicit Sink(mps::ipc::EnvelopeChannel* channel)
		{
			channel->setHandler(
				[this](mps::ipc::EnvelopePtr env)
				{
					RxEnvelope rx;
					if (env->has_invoke())
					{
						rx.hasInvoke = true;
						rx.method = QString::fromStdString(env->invoke().method());
						rx.params = QByteArray::fromStdString(env->invoke().params());
						rx.tabId = env->tab_id();
					}
					if (env->has_invoke_result())
					{
						rx.hasInvokeResult = true;
						rx.params = QByteArray::fromStdString(env->invoke_result().payload());
					}
					if (env->has_error())
					{
						rx.hasError = true;
						rx.errorMessage = QString::fromStdString(env->error().message());
					}
					m_received << rx;
				});
		}

		[[nodiscard]] const QVector<RxEnvelope>& received() const
		{
			return m_received;
		}

		[[nodiscard]] bool gotInvoke(const QString& method) const
		{
			for (const RxEnvelope& rx : m_received)
			{
				if (rx.hasInvoke && rx.method == method)
				{
					return true;
				}
			}
			return false;
		}

		[[nodiscard]] bool gotInvokeResult() const
		{
			for (const RxEnvelope& rx : m_received)
			{
				if (rx.hasInvokeResult)
				{
					return true;
				}
			}
			return false;
		}

		[[nodiscard]] bool gotError() const
		{
			for (const RxEnvelope& rx : m_received)
			{
				if (rx.hasError)
				{
					return true;
				}
			}
			return false;
		}

	private:
		QVector<RxEnvelope> m_received;
	};

	mps::ipc::EnvelopePtr makeInvoke(const char* method, const QByteArray& params, qint64 tabId = 0)
	{
		auto env =
			mps::ipc::makeEnvelope(1, mps::ipc::newCorrelationId(), shell::ipc::v1::DIR_REQ, QDateTime::currentMSecsSinceEpoch(), 0, tabId);
		env->mutable_invoke()->set_method(method);
		env->mutable_invoke()->set_params(params.constData(), static_cast<int>(params.size()));
		return env;
	}
} // namespace

TEST(ClientReservedMethods, ThemeSetIsFrameworkHandledNotProductHandled)
{
	QApplication* app = ensureApp();
	ASSERT_NE(app, nullptr);

	const QString endpoint = QStringLiteral("mps-reserved-%1").arg(QString::fromStdString(mps::ipc::newCorrelationId()));
	QLocalServer::removeServer(endpoint);
	QLocalServer server;
	ASSERT_TRUE(server.listen(endpoint)) << qPrintable(server.errorString());

	std::atomic<int> handlerCalls{0};
	QString handlerMethod;
	QVector<mps::theme::Scheme> appliedSchemes;
	QVector<qint64> createdTabs;

	mps::client::ClientApp client(endpoint, QStringLiteral("token"),
								  [&](qint64 tabId, const QString&) -> std::unique_ptr<mps::client::ContentView>
								  {
									  createdTabs << tabId;
									  return std::make_unique<StubView>(tabId);
								  });
	client.setInvokeHandler(
		[&](mps::client::ContentView*, const QString& method, const QByteArray&, QByteArray* payload, QString*)
		{
			++handlerCalls;
			handlerMethod = method;
			*payload = QByteArrayLiteral("product-pong");
			return true;
		});
	client.setAppearanceHandler(
		[&](mps::theme::Scheme scheme)
		{
			appliedSchemes << scheme;
		});
	client.connectToHost();

	ASSERT_TRUE(server.waitForNewConnection(2000));
	QLocalSocket* peer = server.nextPendingConnection();
	ASSERT_NE(peer, nullptr);
	mps::ipc::EnvelopeChannel hostChannel(peer, nullptr);
	Sink sink(&hostChannel);

	// Host -> Client "theme.set" (dark): framework intercepts, product never sees it.
	MPS_IGNORE_RESULT(hostChannel.send(makeInvoke("theme.set", QByteArrayLiteral("dark"))));
	ASSERT_TRUE(waitUntil(
		[&]
		{
			return sink.gotInvokeResult();
		}));

	EXPECT_EQ(handlerCalls.load(), 0) << "theme.set must NOT reach the product InvokeHandler";
	ASSERT_EQ(appliedSchemes.size(), 1);
	EXPECT_EQ(appliedSchemes.first(), mps::theme::Scheme::Dark);
	for (const RxEnvelope& rx : sink.received())
	{
		if (rx.hasInvokeResult)
		{
			EXPECT_EQ(rx.params, QByteArrayLiteral("dark"));
		}
	}
}

TEST(ClientReservedMethods, ProductInvokeStillReachesHandler)
{
	QApplication* app = ensureApp();
	ASSERT_NE(app, nullptr);

	const QString endpoint = QStringLiteral("mps-reserved-%1").arg(QString::fromStdString(mps::ipc::newCorrelationId()));
	QLocalServer::removeServer(endpoint);
	QLocalServer server;
	ASSERT_TRUE(server.listen(endpoint)) << qPrintable(server.errorString());

	std::atomic<int> handlerCalls{0};

	mps::client::ClientApp client(endpoint, QStringLiteral("token"),
								  [](qint64 tabId, const QString&) -> std::unique_ptr<mps::client::ContentView>
								  {
									  return std::make_unique<StubView>(tabId);
								  });
	client.setInvokeHandler(
		[&](mps::client::ContentView*, const QString& method, const QByteArray&, QByteArray* payload, QString*)
		{
			++handlerCalls;
			EXPECT_EQ(method, QStringLiteral("product.ping"));
			*payload = QByteArrayLiteral("product-pong");
			return true;
		});
	client.connectToHost();

	ASSERT_TRUE(server.waitForNewConnection(2000));
	QLocalSocket* peer = server.nextPendingConnection();
	ASSERT_NE(peer, nullptr);
	mps::ipc::EnvelopeChannel hostChannel(peer, nullptr);
	Sink sink(&hostChannel);

	MPS_IGNORE_RESULT(hostChannel.send(makeInvoke("product.ping", QByteArrayLiteral("x"))));
	ASSERT_TRUE(waitUntil(
		[&]
		{
			return sink.gotInvokeResult();
		}));

	// Control case: non-reserved methods DO reach the product handler.
	EXPECT_EQ(handlerCalls.load(), 1);
	for (const RxEnvelope& rx : sink.received())
	{
		if (rx.hasInvokeResult)
		{
			EXPECT_EQ(rx.params, QByteArrayLiteral("product-pong"));
		}
	}
}

TEST(ClientReservedMethods, TabTitleRequestGoesThroughFrameworkChannel)
{
	QApplication* app = ensureApp();
	ASSERT_NE(app, nullptr);

	const QString endpoint = QStringLiteral("mps-reserved-%1").arg(QString::fromStdString(mps::ipc::newCorrelationId()));
	QLocalServer::removeServer(endpoint);
	QLocalServer server;
	ASSERT_TRUE(server.listen(endpoint)) << qPrintable(server.errorString());

	std::atomic<int> handlerCalls{0};
	StubView* createdView = nullptr;

	mps::client::ClientApp client(endpoint, QStringLiteral("token"),
								  [&](qint64 tabId, const QString&) -> std::unique_ptr<mps::client::ContentView>
								  {
									  auto view = std::make_unique<StubView>(tabId);
									  createdView = view.get();
									  return view;
								  });
	client.setInvokeHandler(
		[&](mps::client::ContentView*, const QString&, const QByteArray&, QByteArray*, QString*)
		{
			++handlerCalls;
			return true;
		});
	client.connectToHost();

	ASSERT_TRUE(server.waitForNewConnection(2000));
	QLocalSocket* peer = server.nextPendingConnection();
	ASSERT_NE(peer, nullptr);
	mps::ipc::EnvelopeChannel hostChannel(peer, nullptr);
	Sink sink(&hostChannel);

	// Host asks the Client to create a view, then the view requests a tab title.
	auto env = mps::ipc::makeEnvelope(1, mps::ipc::newCorrelationId(), shell::ipc::v1::DIR_REQ, QDateTime::currentMSecsSinceEpoch(), 0, 7);
	env->mutable_create_sub_window()->set_title("Tab 7");
	MPS_IGNORE_RESULT(hostChannel.send(env));
	ASSERT_TRUE(waitUntil(
		[&]
		{
			return createdView != nullptr;
		}));

	ASSERT_NE(createdView, nullptr);
	ASSERT_TRUE(createdView->hasTabTitleCallback());
	createdView->requestTabTitle(QStringLiteral("Renamed"));
	ASSERT_TRUE(waitUntil(
		[&]
		{
			return sink.gotInvoke(QStringLiteral("shell.set_tab_title"));
		}));

	// The framework method name left through the framework channel, and the
	// product InvokeHandler was never involved.
	EXPECT_EQ(handlerCalls.load(), 0);
	for (const RxEnvelope& rx : sink.received())
	{
		if (rx.hasInvoke && rx.method == QStringLiteral("shell.set_tab_title"))
		{
			EXPECT_EQ(rx.tabId, qint64(7));
			EXPECT_EQ(rx.params, QByteArrayLiteral("Renamed"));
		}
	}
}

TEST(HostReservedMethods, ThemeAndTabTitleAreFrameworkHandledNotUnimplemented)
{
	QApplication* app = ensureApp();
	ASSERT_NE(app, nullptr);

	const QString endpoint = QStringLiteral("mps-reserved-host-%1").arg(QString::fromStdString(mps::ipc::newCorrelationId()));
	QLocalServer::removeServer(endpoint);
	QLocalServer server;
	ASSERT_TRUE(server.listen(endpoint)) << qPrintable(server.errorString());

	QLocalSocket client;
	client.connectToServer(endpoint);
	ASSERT_TRUE(client.waitForConnected(2000)) << qPrintable(client.errorString());
	ASSERT_TRUE(server.waitForNewConnection(2000));
	QLocalSocket* peer = server.nextPendingConnection();
	ASSERT_NE(peer, nullptr);

	QVector<mps::theme::Scheme> themeRequests;
	QVector<std::pair<qint64, QString>> titleChanges;
	mps::host::ClientSession session(1, endpoint);
	session.attachSocket(peer);

	mps::ipc::EnvelopeChannel clientChannel(&client, nullptr);
	Sink sink(&clientChannel);
	QObject::connect(&session, &mps::host::ClientSession::themeSetRequested, &session,
					 [&](mps::host::ClientSession*, mps::theme::Scheme scheme)
					 {
						 themeRequests << scheme;
					 });
	QObject::connect(&session, &mps::host::ClientSession::tabTitleChanged, &session,
					 [&](mps::host::ClientSession*, qint64 tabId, const QString& title)
					 {
						 titleChanges << qMakePair(tabId, title);
					 });

	// Hello handshake first: sessions reject everything before Hello
	// ("message before Hello, closing"). attachSocket() sessions expect an
	// empty auth token (startClientProcess() is the one that sets it).
	auto hello = mps::ipc::makeEnvelope(1, mps::ipc::newCorrelationId(), shell::ipc::v1::DIR_EVT, QDateTime::currentMSecsSinceEpoch());
	auto* helloMsg = hello->mutable_hello();
	helloMsg->set_min_protocol(1);
	helloMsg->set_max_protocol(1);
	helloMsg->set_pid(0);
	helloMsg->set_app_name("reserved-methods-test");
	MPS_IGNORE_RESULT(clientChannel.send(hello));
	ASSERT_TRUE(waitUntil(
		[&]
		{
			return session.helloSeen();
		}));

	// Client -> Host "theme.set": handled by the framework signal, answered ok.
	MPS_IGNORE_RESULT(clientChannel.send(makeInvoke("theme.set", QByteArrayLiteral("dark"))));
	ASSERT_TRUE(waitUntil(
		[&]
		{
			return !themeRequests.isEmpty();
		}));
	ASSERT_TRUE(waitUntil(
		[&]
		{
			return sink.gotInvokeResult();
		}));
	EXPECT_EQ(themeRequests.first(), mps::theme::Scheme::Dark);
	EXPECT_FALSE(sink.gotError()) << "theme.set must not surface as an error / unimplemented";

	// Client -> Host "shell.set_tab_title": handled by the framework signal, answered ok.
	MPS_IGNORE_RESULT(clientChannel.send(makeInvoke("shell.set_tab_title", QByteArrayLiteral("Hello"), 5)));
	ASSERT_TRUE(waitUntil(
		[&]
		{
			return !titleChanges.isEmpty();
		}));
	ASSERT_TRUE(waitUntil(
		[&]
		{
			return sink.received().size() >= 2;
		}));
	ASSERT_EQ(titleChanges.size(), 1);
	EXPECT_EQ(titleChanges.first().first, qint64(5));
	EXPECT_EQ(titleChanges.first().second, QStringLiteral("Hello"));
	EXPECT_FALSE(sink.gotError()) << "shell.set_tab_title must not surface as an error / unimplemented";

	// Control: an unknown method IS surfaced as unimplemented.
	MPS_IGNORE_RESULT(clientChannel.send(makeInvoke("product.unknown", {})));
	ASSERT_TRUE(waitUntil(
		[&]
		{
			return sink.gotError();
		}));
	for (const RxEnvelope& rx : sink.received())
	{
		if (rx.hasError)
		{
			EXPECT_TRUE(rx.errorMessage.contains(QStringLiteral("not implemented"), Qt::CaseInsensitive));
		}
	}
}

// --- Client → Host generic request channel (ClientSession::setHostRequestHandler).
// Framework-reserved methods are answered by the framework above; everything
// else is offered to the host request handler on a later event-loop turn.

TEST(HostRequestHandler, HandlesUnknownMethodAndRepliesOk)
{
	QApplication* app = ensureApp();
	ASSERT_NE(app, nullptr);

	const QString endpoint = QStringLiteral("mps-hostreq-%1").arg(QString::fromStdString(mps::ipc::newCorrelationId()));
	QLocalServer::removeServer(endpoint);
	QLocalServer server;
	ASSERT_TRUE(server.listen(endpoint)) << qPrintable(server.errorString());

	QLocalSocket client;
	client.connectToServer(endpoint);
	ASSERT_TRUE(client.waitForConnected(2000)) << qPrintable(client.errorString());
	ASSERT_TRUE(server.waitForNewConnection(2000));
	QLocalSocket* peer = server.nextPendingConnection();
	ASSERT_NE(peer, nullptr);

	mps::host::ClientSession session(1, endpoint);
	session.attachSocket(peer);

	QString seenMethod;
	QByteArray seenParams;
	qint64 seenTabId = 0;
	int handlerCalls = 0;
	session.setHostRequestHandler(
		[&](mps::host::ClientSession*, qint64 tabId, const QString& method, const QByteArray& params, QString*)
		{
			++handlerCalls;
			seenMethod = method;
			seenParams = params;
			seenTabId = tabId;
			return true;
		});

	mps::ipc::EnvelopeChannel clientChannel(&client, nullptr);
	Sink sink(&clientChannel);

	auto hello = mps::ipc::makeEnvelope(1, mps::ipc::newCorrelationId(), shell::ipc::v1::DIR_EVT, QDateTime::currentMSecsSinceEpoch());
	auto* helloMsg = hello->mutable_hello();
	helloMsg->set_min_protocol(1);
	helloMsg->set_max_protocol(1);
	helloMsg->set_pid(0);
	helloMsg->set_app_name("host-request-test");
	MPS_IGNORE_RESULT(clientChannel.send(hello));
	ASSERT_TRUE(waitUntil(
		[&]
		{
			return session.helloSeen();
		}));

	MPS_IGNORE_RESULT(clientChannel.send(makeInvoke("volition.request_open", QByteArrayLiteral("C:/x.txt"), 42)));
	ASSERT_TRUE(waitUntil(
		[&]
		{
			return sink.gotInvokeResult();
		}));

	EXPECT_EQ(handlerCalls, 1);
	EXPECT_EQ(seenMethod, QStringLiteral("volition.request_open"));
	EXPECT_EQ(seenParams, QByteArrayLiteral("C:/x.txt"));
	EXPECT_EQ(seenTabId, qint64(42));
	EXPECT_FALSE(sink.gotError());
}

TEST(HostRequestHandler, FalseWithErrorAnswersRpcError)
{
	QApplication* app = ensureApp();
	ASSERT_NE(app, nullptr);

	const QString endpoint = QStringLiteral("mps-hostreq-%1").arg(QString::fromStdString(mps::ipc::newCorrelationId()));
	QLocalServer::removeServer(endpoint);
	QLocalServer server;
	ASSERT_TRUE(server.listen(endpoint)) << qPrintable(server.errorString());

	QLocalSocket client;
	client.connectToServer(endpoint);
	ASSERT_TRUE(client.waitForConnected(2000)) << qPrintable(client.errorString());
	ASSERT_TRUE(server.waitForNewConnection(2000));
	QLocalSocket* peer = server.nextPendingConnection();
	ASSERT_NE(peer, nullptr);

	mps::host::ClientSession session(1, endpoint);
	session.attachSocket(peer);
	session.setHostRequestHandler(
		[](mps::host::ClientSession*, qint64, const QString&, const QByteArray&, QString* error)
		{
			if (error)
			{
				*error = QStringLiteral("bad path");
			}
			return false;
		});

	mps::ipc::EnvelopeChannel clientChannel(&client, nullptr);
	Sink sink(&clientChannel);

	auto hello = mps::ipc::makeEnvelope(1, mps::ipc::newCorrelationId(), shell::ipc::v1::DIR_EVT, QDateTime::currentMSecsSinceEpoch());
	auto* helloMsg = hello->mutable_hello();
	helloMsg->set_min_protocol(1);
	helloMsg->set_max_protocol(1);
	helloMsg->set_pid(0);
	helloMsg->set_app_name("host-request-test");
	MPS_IGNORE_RESULT(clientChannel.send(hello));
	ASSERT_TRUE(waitUntil(
		[&]
		{
			return session.helloSeen();
		}));

	MPS_IGNORE_RESULT(clientChannel.send(makeInvoke("volition.request_open", {}, 1)));
	ASSERT_TRUE(waitUntil(
		[&]
		{
			return sink.gotError();
		}));

	bool sawRpcError = false;
	for (const RxEnvelope& rx : sink.received())
	{
		if (rx.hasError)
		{
			sawRpcError = true;
			EXPECT_EQ(rx.errorMessage, QStringLiteral("bad path"));
		}
	}
	EXPECT_TRUE(sawRpcError);
}

TEST(HostRequestHandler, FalseWithEmptyErrorAnswersUnimplemented)
{
	QApplication* app = ensureApp();
	ASSERT_NE(app, nullptr);

	const QString endpoint = QStringLiteral("mps-hostreq-%1").arg(QString::fromStdString(mps::ipc::newCorrelationId()));
	QLocalServer::removeServer(endpoint);
	QLocalServer server;
	ASSERT_TRUE(server.listen(endpoint)) << qPrintable(server.errorString());

	QLocalSocket client;
	client.connectToServer(endpoint);
	ASSERT_TRUE(client.waitForConnected(2000)) << qPrintable(client.errorString());
	ASSERT_TRUE(server.waitForNewConnection(2000));
	QLocalSocket* peer = server.nextPendingConnection();
	ASSERT_NE(peer, nullptr);

	mps::host::ClientSession session(1, endpoint);
	session.attachSocket(peer);
	int handlerCalls = 0;
	session.setHostRequestHandler(
		[&](mps::host::ClientSession*, qint64, const QString&, const QByteArray&, QString*)
		{
			++handlerCalls;
			return false;
		});

	mps::ipc::EnvelopeChannel clientChannel(&client, nullptr);
	Sink sink(&clientChannel);

	auto hello = mps::ipc::makeEnvelope(1, mps::ipc::newCorrelationId(), shell::ipc::v1::DIR_EVT, QDateTime::currentMSecsSinceEpoch());
	auto* helloMsg = hello->mutable_hello();
	helloMsg->set_min_protocol(1);
	helloMsg->set_max_protocol(1);
	helloMsg->set_pid(0);
	helloMsg->set_app_name("host-request-test");
	MPS_IGNORE_RESULT(clientChannel.send(hello));
	ASSERT_TRUE(waitUntil(
		[&]
		{
			return session.helloSeen();
		}));

	MPS_IGNORE_RESULT(clientChannel.send(makeInvoke("product.unknown", {})));
	ASSERT_TRUE(waitUntil(
		[&]
		{
			return sink.gotError();
		}));

	EXPECT_EQ(handlerCalls, 1);
	for (const RxEnvelope& rx : sink.received())
	{
		if (rx.hasError)
		{
			EXPECT_TRUE(rx.errorMessage.contains(QStringLiteral("not implemented"), Qt::CaseInsensitive));
		}
	}
}

TEST(HostRequestHandler, NoHandlerAnswersUnimplemented)
{
	QApplication* app = ensureApp();
	ASSERT_NE(app, nullptr);

	const QString endpoint = QStringLiteral("mps-hostreq-%1").arg(QString::fromStdString(mps::ipc::newCorrelationId()));
	QLocalServer::removeServer(endpoint);
	QLocalServer server;
	ASSERT_TRUE(server.listen(endpoint)) << qPrintable(server.errorString());

	QLocalSocket client;
	client.connectToServer(endpoint);
	ASSERT_TRUE(client.waitForConnected(2000)) << qPrintable(client.errorString());
	ASSERT_TRUE(server.waitForNewConnection(2000));
	QLocalSocket* peer = server.nextPendingConnection();
	ASSERT_NE(peer, nullptr);

	mps::host::ClientSession session(1, endpoint);
	session.attachSocket(peer);

	mps::ipc::EnvelopeChannel clientChannel(&client, nullptr);
	Sink sink(&clientChannel);

	auto hello = mps::ipc::makeEnvelope(1, mps::ipc::newCorrelationId(), shell::ipc::v1::DIR_EVT, QDateTime::currentMSecsSinceEpoch());
	auto* helloMsg = hello->mutable_hello();
	helloMsg->set_min_protocol(1);
	helloMsg->set_max_protocol(1);
	helloMsg->set_pid(0);
	helloMsg->set_app_name("host-request-test");
	MPS_IGNORE_RESULT(clientChannel.send(hello));
	ASSERT_TRUE(waitUntil(
		[&]
		{
			return session.helloSeen();
		}));

	MPS_IGNORE_RESULT(clientChannel.send(makeInvoke("product.unknown", {})));
	ASSERT_TRUE(waitUntil(
		[&]
		{
			return sink.gotError();
		}));

	for (const RxEnvelope& rx : sink.received())
	{
		if (rx.hasError)
		{
			EXPECT_TRUE(rx.errorMessage.contains(QStringLiteral("not implemented"), Qt::CaseInsensitive));
		}
	}
}

TEST(HostRequestHandler, FrameworkMethodsNotPassedToHandler)
{
	QApplication* app = ensureApp();
	ASSERT_NE(app, nullptr);

	const QString endpoint = QStringLiteral("mps-hostreq-%1").arg(QString::fromStdString(mps::ipc::newCorrelationId()));
	QLocalServer::removeServer(endpoint);
	QLocalServer server;
	ASSERT_TRUE(server.listen(endpoint)) << qPrintable(server.errorString());

	QLocalSocket client;
	client.connectToServer(endpoint);
	ASSERT_TRUE(client.waitForConnected(2000)) << qPrintable(client.errorString());
	ASSERT_TRUE(server.waitForNewConnection(2000));
	QLocalSocket* peer = server.nextPendingConnection();
	ASSERT_NE(peer, nullptr);

	mps::host::ClientSession session(1, endpoint);
	session.attachSocket(peer);
	int handlerCalls = 0;
	session.setHostRequestHandler(
		[&](mps::host::ClientSession*, qint64, const QString&, const QByteArray&, QString*)
		{
			++handlerCalls;
			return true;
		});

	mps::ipc::EnvelopeChannel clientChannel(&client, nullptr);
	Sink sink(&clientChannel);

	auto hello = mps::ipc::makeEnvelope(1, mps::ipc::newCorrelationId(), shell::ipc::v1::DIR_EVT, QDateTime::currentMSecsSinceEpoch());
	auto* helloMsg = hello->mutable_hello();
	helloMsg->set_min_protocol(1);
	helloMsg->set_max_protocol(1);
	helloMsg->set_pid(0);
	helloMsg->set_app_name("host-request-test");
	MPS_IGNORE_RESULT(clientChannel.send(hello));
	ASSERT_TRUE(waitUntil(
		[&]
		{
			return session.helloSeen();
		}));

	MPS_IGNORE_RESULT(clientChannel.send(makeInvoke("theme.set", QByteArrayLiteral("dark"))));
	MPS_IGNORE_RESULT(clientChannel.send(makeInvoke("shell.set_tab_title", QByteArrayLiteral("Hi"), 9)));
	ASSERT_TRUE(waitUntil(
		[&]
		{
			return sink.received().size() >= 2;
		}));

	// Framework methods are answered by the framework; the product handler never
	// sees them.
	EXPECT_EQ(handlerCalls, 0);
	EXPECT_FALSE(sink.gotError());
}

TEST(ClientAppRequestHost, ReturnsFalseWithoutChannel)
{
	QApplication* app = ensureApp();
	ASSERT_NE(app, nullptr);

	mps::client::ClientApp client(QStringLiteral("endpoint"), QStringLiteral("token"),
								  [](qint64 tabId, const QString&) -> std::unique_ptr<mps::client::ContentView>
								  {
									  return std::make_unique<StubView>(tabId);
								  });
	// connectToHost() was never called: m_channel is null, so requestHost must
	// refuse rather than send.
	EXPECT_FALSE(client.requestHost(QStringLiteral("volition.request_open"), QByteArrayLiteral("x"), 7));
}

int main(int argc, char** argv)
{
	qputenv("QT_QPA_PLATFORM", "offscreen");
	::testing::InitGoogleTest(&argc, argv);
	QApplication app(argc, argv);
	return RUN_ALL_TESTS();
}
