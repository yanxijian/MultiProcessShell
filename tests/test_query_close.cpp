// Phase 1b lock: QueryCloseSubWindow honors ContentView::queryClose().
//
// The framework understands only Allow / Deny. On Deny the Host tab is kept
// (accept=false, no SubWindowRemoved, the view survives); on Allow the view is
// closed as before. A QueryClose for an unknown tab answers Allow by default
// (never a null deref, never a silent rejection). Drives real QLocalSocket
// pairs — no QProcess. The product's prompting / saving happens inside
// queryClose() and is deliberately NOT modeled here (MPS never interprets why).
#include "client_app.hpp"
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
#include <QTimer>
#include <QWidget>

#include <atomic>
#include <functional>
#include <gtest/gtest.h>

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

	class CloseStubView final : public mps::client::ContentView
	{
	public:
		explicit CloseStubView(qint64 tabId)
			: m_tabId(tabId)
			, m_widget(new QWidget)
		{
		}

		~CloseStubView() override
		{
			m_widget->deleteLater();
			++destructions;
		}

		[[nodiscard]] QWidget* widget() override
		{
			return m_widget;
		}

		[[nodiscard]] qint64 tabId() const override
		{
			return m_tabId;
		}

		[[nodiscard]] mps::client::CloseDecision queryClose() override
		{
			++queryCloseCalls;
			if (blockInsideQueryClose)
			{
				// Simulate a modal prompt: nested event loop (posted events and
				// socket deliveries keep flowing, exactly like a real dialog).
				QEventLoop loop;
				QTimer::singleShot(300, &loop, &QEventLoop::quit);
				loop.exec();
			}
			return nextDecision;
		}

		mps::client::CloseDecision nextDecision = mps::client::CloseDecision::Allow;
		bool blockInsideQueryClose = false;
		static inline std::atomic<int> queryCloseCalls{0};
		static inline std::atomic<int> destructions{0};

	private:
		qint64 m_tabId = 0;
		QWidget* m_widget = nullptr;
	};

	struct RxEnvelope
	{
		bool hasQueryCloseResult = false;
		bool accept = false;
		bool hasSubWindowRemoved = false;
		qint64 tabId = 0;
	};

	class Sink final : public QObject
	{
	public:
		explicit Sink(mps::ipc::EnvelopeChannel* channel)
		{
			channel->setHandler(
				[this](mps::ipc::EnvelopePtr env)
				{
					RxEnvelope rx;
					rx.tabId = env->tab_id();
					rx.hasQueryCloseResult = env->has_query_close_sub_window_result();
					if (rx.hasQueryCloseResult)
					{
						rx.accept = env->query_close_sub_window_result().accept();
					}
					rx.hasSubWindowRemoved = env->has_sub_window_removed();
					m_received << rx;
				});
		}

		[[nodiscard]] bool gotQueryCloseResult(bool accept) const
		{
			return closeResults(accept) > 0;
		}

		[[nodiscard]] int closeResults(bool accept) const
		{
			int n = 0;
			for (const RxEnvelope& rx : m_received)
			{
				if (rx.hasQueryCloseResult && rx.accept == accept)
				{
					++n;
				}
			}
			return n;
		}

		[[nodiscard]] bool gotSubWindowRemoved() const
		{
			for (const RxEnvelope& rx : m_received)
			{
				if (rx.hasSubWindowRemoved)
				{
					return true;
				}
			}
			return false;
		}

	private:
		QVector<RxEnvelope> m_received;
	};

	mps::ipc::EnvelopePtr makeQueryClose(qint64 tabId)
	{
		auto env =
			mps::ipc::makeEnvelope(1, mps::ipc::newCorrelationId(), shell::ipc::v1::DIR_REQ, QDateTime::currentMSecsSinceEpoch(), 0, tabId);
		env->mutable_query_close_sub_window();
		return env;
	}

	mps::ipc::EnvelopePtr makeCreateSubWindow(qint64 tabId, const QString& title)
	{
		auto env =
			mps::ipc::makeEnvelope(1, mps::ipc::newCorrelationId(), shell::ipc::v1::DIR_REQ, QDateTime::currentMSecsSinceEpoch(), 0, tabId);
		env->mutable_create_sub_window()->set_title(title.toStdString());
		return env;
	}
} // namespace

TEST(QueryClose, DenyKeepsTabAndViewAlive)
{
	QApplication* app = ensureApp();
	ASSERT_NE(app, nullptr);
	CloseStubView::destructions = 0;
	CloseStubView::queryCloseCalls = 0;

	const QString endpoint = QStringLiteral("mps-close-%1").arg(QString::fromStdString(mps::ipc::newCorrelationId()));
	QLocalServer::removeServer(endpoint);
	QLocalServer server;
	ASSERT_TRUE(server.listen(endpoint)) << qPrintable(server.errorString());

	CloseStubView* view = nullptr;
	mps::client::ClientApp client(endpoint, QStringLiteral("token"),
								  [&](qint64 tabId, const QString&) -> std::unique_ptr<mps::client::ContentView>
								  {
									  auto stub = std::make_unique<CloseStubView>(tabId);
									  view = stub.get();
									  return stub;
								  });
	client.connectToHost();

	ASSERT_TRUE(server.waitForNewConnection(2000));
	QLocalSocket* peer = server.nextPendingConnection();
	ASSERT_NE(peer, nullptr);
	mps::ipc::EnvelopeChannel hostChannel(peer, nullptr);
	Sink sink(&hostChannel);

	MPS_IGNORE_RESULT(hostChannel.send(makeCreateSubWindow(9, QStringLiteral("Tab 9"))));
	ASSERT_TRUE(waitUntil(
		[&]
		{
			return view != nullptr;
		}));
	ASSERT_NE(view, nullptr);

	view->nextDecision = mps::client::CloseDecision::Deny;
	MPS_IGNORE_RESULT(hostChannel.send(makeQueryClose(9)));
	ASSERT_TRUE(waitUntil(
		[&]
		{
			return sink.gotQueryCloseResult(false);
		}));

	// Deny: tab kept — no SubWindowRemoved, the view is still alive, and the
	// product was asked exactly once.
	EXPECT_FALSE(sink.gotSubWindowRemoved());
	EXPECT_EQ(CloseStubView::destructions.load(), 0);
	EXPECT_EQ(CloseStubView::queryCloseCalls.load(), 1);
}

TEST(QueryClose, AllowClosesTabAndView)
{
	QApplication* app = ensureApp();
	ASSERT_NE(app, nullptr);
	CloseStubView::destructions = 0;
	CloseStubView::queryCloseCalls = 0;

	const QString endpoint = QStringLiteral("mps-close-%1").arg(QString::fromStdString(mps::ipc::newCorrelationId()));
	QLocalServer::removeServer(endpoint);
	QLocalServer server;
	ASSERT_TRUE(server.listen(endpoint)) << qPrintable(server.errorString());

	CloseStubView* view = nullptr;
	mps::client::ClientApp client(endpoint, QStringLiteral("token"),
								  [&](qint64 tabId, const QString&) -> std::unique_ptr<mps::client::ContentView>
								  {
									  auto stub = std::make_unique<CloseStubView>(tabId);
									  view = stub.get();
									  return stub;
								  });
	client.connectToHost();

	ASSERT_TRUE(server.waitForNewConnection(2000));
	QLocalSocket* peer = server.nextPendingConnection();
	ASSERT_NE(peer, nullptr);
	mps::ipc::EnvelopeChannel hostChannel(peer, nullptr);
	Sink sink(&hostChannel);

	MPS_IGNORE_RESULT(hostChannel.send(makeCreateSubWindow(9, QStringLiteral("Tab 9"))));
	ASSERT_TRUE(waitUntil(
		[&]
		{
			return view != nullptr;
		}));
	ASSERT_NE(view, nullptr);

	view->nextDecision = mps::client::CloseDecision::Allow;
	MPS_IGNORE_RESULT(hostChannel.send(makeQueryClose(9)));
	ASSERT_TRUE(waitUntil(
		[&]
		{
			return sink.gotQueryCloseResult(true);
		}));
	ASSERT_TRUE(waitUntil(
		[&]
		{
			return sink.gotSubWindowRemoved();
		}));
	ASSERT_TRUE(waitUntil(
		[&]
		{
			return CloseStubView::destructions.load() >= 1;
		}));
}

TEST(QueryClose, UnknownTabDoesNotConsultActiveView)
{
	QApplication* app = ensureApp();
	ASSERT_NE(app, nullptr);
	CloseStubView::destructions = 0;
	CloseStubView::queryCloseCalls = 0;

	const QString endpoint = QStringLiteral("mps-close-%1").arg(QString::fromStdString(mps::ipc::newCorrelationId()));
	QLocalServer::removeServer(endpoint);
	QLocalServer server;
	ASSERT_TRUE(server.listen(endpoint)) << qPrintable(server.errorString());

	CloseStubView* view = nullptr;
	mps::client::ClientApp client(endpoint, QStringLiteral("token"),
								  [&](qint64 tabId, const QString&) -> std::unique_ptr<mps::client::ContentView>
								  {
									  auto stub = std::make_unique<CloseStubView>(tabId);
									  view = stub.get();
									  return stub;
								  });
	client.connectToHost();

	ASSERT_TRUE(server.waitForNewConnection(2000));
	QLocalSocket* peer = server.nextPendingConnection();
	ASSERT_NE(peer, nullptr);
	mps::ipc::EnvelopeChannel hostChannel(peer, nullptr);
	Sink sink(&hostChannel);

	// One live, active view that would Deny its own close.
	MPS_IGNORE_RESULT(hostChannel.send(makeCreateSubWindow(9, QStringLiteral("Tab 9"))));
	ASSERT_TRUE(waitUntil(
		[&]
		{
			return view != nullptr;
		}));
	ASSERT_NE(view, nullptr);
	view->nextDecision = mps::client::CloseDecision::Deny;

	// QueryClose for an unknown tab must NOT consult the active view: the
	// unknown tab answers Allow, and the active view is never asked.
	MPS_IGNORE_RESULT(hostChannel.send(makeQueryClose(42)));
	ASSERT_TRUE(waitUntil(
		[&]
		{
			return sink.gotQueryCloseResult(true);
		}));
	EXPECT_FALSE(sink.gotSubWindowRemoved());
	EXPECT_EQ(CloseStubView::queryCloseCalls.load(), 0);
	EXPECT_EQ(CloseStubView::destructions.load(), 0);

	// Control: closing the view's real tab still consults it.
	MPS_IGNORE_RESULT(hostChannel.send(makeQueryClose(9)));
	ASSERT_TRUE(waitUntil(
		[&]
		{
			return sink.gotQueryCloseResult(false);
		}));
	EXPECT_EQ(CloseStubView::queryCloseCalls.load(), 1);
	EXPECT_EQ(CloseStubView::destructions.load(), 0);
}

TEST(QueryClose, ReentrantQueryCloseDoesNotReenterProduct)
{
	QApplication* app = ensureApp();
	ASSERT_NE(app, nullptr);
	CloseStubView::destructions = 0;
	CloseStubView::queryCloseCalls = 0;

	const QString endpoint = QStringLiteral("mps-close-%1").arg(QString::fromStdString(mps::ipc::newCorrelationId()));
	QLocalServer::removeServer(endpoint);
	QLocalServer server;
	ASSERT_TRUE(server.listen(endpoint)) << qPrintable(server.errorString());

	CloseStubView* view = nullptr;
	mps::client::ClientApp client(endpoint, QStringLiteral("token"),
								  [&](qint64 tabId, const QString&) -> std::unique_ptr<mps::client::ContentView>
								  {
									  auto stub = std::make_unique<CloseStubView>(tabId);
									  view = stub.get();
									  return stub;
								  });
	client.connectToHost();

	ASSERT_TRUE(server.waitForNewConnection(2000));
	QLocalSocket* peer = server.nextPendingConnection();
	ASSERT_NE(peer, nullptr);
	mps::ipc::EnvelopeChannel hostChannel(peer, nullptr);
	Sink sink(&hostChannel);

	MPS_IGNORE_RESULT(hostChannel.send(makeCreateSubWindow(9, QStringLiteral("Tab 9"))));
	ASSERT_TRUE(waitUntil(
		[&]
		{
			return view != nullptr;
		}));
	ASSERT_NE(view, nullptr);

	// The product's queryClose() blocks in a nested loop (a modal prompt). A
	// second QueryClose delivered while it is up must be answered Deny by the
	// reentry guard WITHOUT calling queryClose() again (no stacked dialog).
	view->blockInsideQueryClose = true;
	view->nextDecision = mps::client::CloseDecision::Allow;
	QTimer::singleShot(100,
					   [&hostChannel]()
					   {
						   MPS_IGNORE_RESULT(hostChannel.send(makeQueryClose(9)));
					   });
	MPS_IGNORE_RESULT(hostChannel.send(makeQueryClose(9)));

	ASSERT_TRUE(waitUntil(
		[&]
		{
			return sink.closeResults(false) == 1 && sink.closeResults(true) == 1;
		}));
	ASSERT_TRUE(waitUntil(
		[&]
		{
			return sink.gotSubWindowRemoved();
		}));
	ASSERT_TRUE(waitUntil(
		[&]
		{
			return CloseStubView::destructions.load() >= 1;
		}));

	// The product was entered exactly once; the reentrant query never reached it.
	EXPECT_EQ(CloseStubView::queryCloseCalls.load(), 1);
}

TEST(QueryClose, UnknownTabDefaultsToAllowWithoutCrashing)
{
	QApplication* app = ensureApp();
	ASSERT_NE(app, nullptr);
	CloseStubView::destructions = 0;
	CloseStubView::queryCloseCalls = 0;

	const QString endpoint = QStringLiteral("mps-close-%1").arg(QString::fromStdString(mps::ipc::newCorrelationId()));
	QLocalServer::removeServer(endpoint);
	QLocalServer server;
	ASSERT_TRUE(server.listen(endpoint)) << qPrintable(server.errorString());

	// No factory products at all: no view exists for the queried tab.
	mps::client::ClientApp client(endpoint, QStringLiteral("token"),
								  [](qint64 tabId, const QString&) -> std::unique_ptr<mps::client::ContentView>
								  {
									  return std::make_unique<CloseStubView>(tabId);
								  });
	client.connectToHost();

	ASSERT_TRUE(server.waitForNewConnection(2000));
	QLocalSocket* peer = server.nextPendingConnection();
	ASSERT_NE(peer, nullptr);
	mps::ipc::EnvelopeChannel hostChannel(peer, nullptr);
	Sink sink(&hostChannel);

	MPS_IGNORE_RESULT(hostChannel.send(makeQueryClose(42)));
	ASSERT_TRUE(waitUntil(
		[&]
		{
			return sink.gotQueryCloseResult(true);
		}));
	EXPECT_FALSE(sink.gotSubWindowRemoved());
	EXPECT_EQ(CloseStubView::destructions.load(), 0);
}

int main(int argc, char** argv)
{
	qputenv("QT_QPA_PLATFORM", "offscreen");
	::testing::InitGoogleTest(&argc, argv);
	QApplication app(argc, argv);
	return RUN_ALL_TESTS();
}
