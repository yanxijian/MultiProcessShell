#include "client_session.hpp"
#include "envelope_builder.hpp"
#include "mps_util.hpp"

#include <QCoreApplication>
#include <QDateTime>
#include <QEventLoop>
#include <QLocalServer>
#include <QLocalSocket>
#include <QTimer>
#include <QUuid>

#include <gtest/gtest.h>

namespace
{
	QCoreApplication* ensureCoreApp()
	{
		if (QCoreApplication::instance())
		{
			return qobject_cast<QCoreApplication*>(QCoreApplication::instance());
		}
		static int argc = 1;
		static char name[] = "mps_session_tests";
		static char* argv[] = {name, nullptr};
		static QCoreApplication app(argc, argv);
		return &app;
	}
} // namespace

TEST(ClientSessionInvoke, TimesOutExactlyOnce)
{
	QCoreApplication* app = ensureCoreApp();
	ASSERT_NE(app, nullptr);

	const QString endpoint = QStringLiteral("mps-invoke-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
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
	session.setInvokeTimeoutMs(120);
	session.attachSocket(peer);

	int calls = 0;
	bool lastOk = true;
	QString lastError;
	session.sendInvoke(QStringLiteral("test.never_replies"), {}, 0,
					   [&](bool ok, const QByteArray&, const QString& error)
					   {
						   ++calls;
						   lastOk = ok;
						   lastError = error;
					   });

	QEventLoop loop;
	QTimer::singleShot(600, &loop, &QEventLoop::quit);
	loop.exec();

	EXPECT_EQ(calls, 1);
	EXPECT_FALSE(lastOk);
	EXPECT_TRUE(lastError.contains(QStringLiteral("timed out"))) << qPrintable(lastError);

	// The timeout entry is erased before the callback; nothing may fire twice.
	QEventLoop settle;
	QTimer::singleShot(250, &settle, &QEventLoop::quit);
	settle.exec();
	EXPECT_EQ(calls, 1);
}

// Phase 1a: the session lifecycle transition table. Dead is terminal and
// never returns to Ready; the illegal rows below must all be rejected.
TEST(ClientSessionState, TransitionTableAcceptsLegalAndRejectsIllegal)
{
	using mps::host::SessionState;
	const auto legal = [](SessionState from, SessionState to)
	{
		return mps::host::isValidSessionTransition(from, to);
	};

	// Legal rows.
	EXPECT_TRUE(legal(SessionState::Connecting, SessionState::Handshaking));
	EXPECT_TRUE(legal(SessionState::Connecting, SessionState::Dead));
	EXPECT_TRUE(legal(SessionState::Handshaking, SessionState::Ready));
	EXPECT_TRUE(legal(SessionState::Handshaking, SessionState::Dead));
	EXPECT_TRUE(legal(SessionState::Ready, SessionState::Unhealthy));
	EXPECT_TRUE(legal(SessionState::Ready, SessionState::Dead));
	EXPECT_TRUE(legal(SessionState::Unhealthy, SessionState::Ready));
	EXPECT_TRUE(legal(SessionState::Unhealthy, SessionState::Dead));

	const SessionState all[] = {SessionState::Connecting, SessionState::Handshaking, SessionState::Ready, SessionState::Unhealthy,
								SessionState::Dead};
	// Full expected matrix, rows = from, cols = to
	// (Connecting, Handshaking, Ready, Unhealthy, Dead).
	const bool expected[5][5] = {
		/* Connecting:  */ {false, true, false, false, true},
		/* Handshaking: */ {false, false, true, false, true},
		/* Ready:       */ {false, false, false, true, true},
		/* Unhealthy:   */ {false, false, true, false, true},
		/* Dead:        */ {false, false, false, false, false},
	};
	for (int from = 0; from < 5; ++from)
	{
		for (int to = 0; to < 5; ++to)
		{
			EXPECT_EQ(mps::host::isValidSessionTransition(all[from], all[to]), expected[from][to]) << "from=" << from << " to=" << to;
		}
	}
	EXPECT_FALSE(legal(SessionState::Dead, SessionState::Ready));
	EXPECT_FALSE(legal(SessionState::Dead, SessionState::Dead));
	EXPECT_FALSE(legal(SessionState::Connecting, SessionState::Ready));
	EXPECT_FALSE(legal(SessionState::Connecting, SessionState::Unhealthy));
	EXPECT_FALSE(legal(SessionState::Handshaking, SessionState::Handshaking));
	EXPECT_FALSE(legal(SessionState::Ready, SessionState::Handshaking));
	EXPECT_FALSE(legal(SessionState::Unhealthy, SessionState::Unhealthy));
}

// Phase 4 (drag): a tab whose Client is Unhealthy/Dead must not be reparented
// (SetParent across shells would block the Host on a hung Client UI thread).
TEST(SessionState, UnhealthyAndDeadCannotMigrateTab)
{
	using mps::host::SessionState;
	EXPECT_TRUE(mps::host::canMigrateTab(SessionState::Connecting));
	EXPECT_TRUE(mps::host::canMigrateTab(SessionState::Handshaking));
	EXPECT_TRUE(mps::host::canMigrateTab(SessionState::Ready));
	EXPECT_FALSE(mps::host::canMigrateTab(SessionState::Unhealthy));
	EXPECT_FALSE(mps::host::canMigrateTab(SessionState::Dead));
}

// Phase 1a fix: a session that died (invalid Hello token) ignores everything
// that arrives afterwards — a valid Hello must not produce a HelloAck /
// sessionHelloOk, MainWindowAdded must not produce sessionReady, and the
// state stays Dead.
TEST(ClientSessionState, DeadSessionIgnoresHelloAndOtherEnvelopes)
{
	QCoreApplication* app = ensureCoreApp();
	ASSERT_NE(app, nullptr);

	const QString endpoint = QStringLiteral("mps-deadmsg-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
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
	EXPECT_EQ(session.state(), mps::host::SessionState::Handshaking);

	int deadCount = 0;
	int helloOkCount = 0;
	int readyCount = 0;
	QObject::connect(&session, &mps::host::ClientSession::sessionDead, &session,
					 [&](mps::host::ClientSession*)
					 {
						 ++deadCount;
					 });
	QObject::connect(&session, &mps::host::ClientSession::sessionHelloOk, &session,
					 [&](mps::host::ClientSession*)
					 {
						 ++helloOkCount;
					 });
	QObject::connect(&session, &mps::host::ClientSession::sessionReady, &session,
					 [&](mps::host::ClientSession*)
					 {
						 ++readyCount;
					 });

	mps::ipc::EnvelopeChannel clientChannel(&client, nullptr);

	// Kill the session: attachSocket() sessions expect an empty token, so a
	// non-empty token fails the Hello check and marks the session Dead.
	auto badHello = mps::ipc::makeEnvelope(1, mps::ipc::newCorrelationId(), shell::ipc::v1::DIR_EVT, QDateTime::currentMSecsSinceEpoch());
	auto* bad = badHello->mutable_hello();
	bad->set_min_protocol(1);
	bad->set_max_protocol(1);
	bad->set_app_name("bad");
	bad->set_auth_token("wrong-token");
	MPS_IGNORE_RESULT(clientChannel.send(badHello));

	QEventLoop deadLoop;
	QTimer::singleShot(300, &deadLoop, &QEventLoop::quit);
	deadLoop.exec();

	EXPECT_EQ(deadCount, 1);
	EXPECT_EQ(session.state(), mps::host::SessionState::Dead);
	EXPECT_TRUE(session.isDead());
	EXPECT_EQ(helloOkCount, 0);

	// After death: a correct Hello and a MainWindowAdded must both be ignored.
	auto goodHello = mps::ipc::makeEnvelope(1, mps::ipc::newCorrelationId(), shell::ipc::v1::DIR_EVT, QDateTime::currentMSecsSinceEpoch());
	auto* hello = goodHello->mutable_hello();
	hello->set_min_protocol(1);
	hello->set_max_protocol(1);
	hello->set_app_name("reviver");
	hello->set_pid(0);
	MPS_IGNORE_RESULT(clientChannel.send(goodHello));

	auto windowAdded =
		mps::ipc::makeEnvelope(1, mps::ipc::newCorrelationId(), shell::ipc::v1::DIR_EVT, QDateTime::currentMSecsSinceEpoch());
	windowAdded->mutable_main_window_added()->set_wid(12345);
	windowAdded->mutable_main_window_added()->set_pid(0);
	windowAdded->mutable_main_window_added()->set_visible(true);
	MPS_IGNORE_RESULT(clientChannel.send(windowAdded));

	QEventLoop settle;
	QTimer::singleShot(300, &settle, &QEventLoop::quit);
	settle.exec();

	EXPECT_EQ(deadCount, 1);	// still exactly one death
	EXPECT_EQ(helloOkCount, 0); // no HelloAck path ran
	EXPECT_EQ(readyCount, 0);	// MainWindowAdded did not emit sessionReady
	EXPECT_EQ(session.state(), mps::host::SessionState::Dead);
	EXPECT_FALSE(session.embedRootSeen());
	EXPECT_FALSE(session.helloSeen());
}

// Phase 1a: a session that died (disconnected before Hello) stays Dead —
// nothing that arrives afterwards may move it back.
TEST(ClientSessionState, DeadSessionNeverRevives)
{
	QCoreApplication* app = ensureCoreApp();
	ASSERT_NE(app, nullptr);

	const QString endpoint = QStringLiteral("mps-dead-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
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
	EXPECT_EQ(session.state(), mps::host::SessionState::Connecting);
	session.attachSocket(peer);
	EXPECT_EQ(session.state(), mps::host::SessionState::Handshaking);
	EXPECT_FALSE(session.helloSeen());
	EXPECT_FALSE(session.isDead());

	int deadCount = 0;
	int helloOkCount = 0;
	QObject::connect(&session, &mps::host::ClientSession::sessionDead, &session,
					 [&](mps::host::ClientSession*)
					 {
						 ++deadCount;
					 });
	QObject::connect(&session, &mps::host::ClientSession::sessionHelloOk, &session,
					 [&](mps::host::ClientSession*)
					 {
						 ++helloOkCount;
					 });

	// Client side drops the socket: the session goes Dead (once). abort()
	// closes synchronously on Windows (waitForDisconnected would complain).
	client.abort();

	QEventLoop loop;
	QTimer::singleShot(300, &loop, &QEventLoop::quit);
	loop.exec();

	EXPECT_EQ(deadCount, 1);
	EXPECT_EQ(session.state(), mps::host::SessionState::Dead);
	EXPECT_TRUE(session.isDead());

	// Anything after death cannot revive it, not even markDead again.
	session.terminateProcess();
	EXPECT_EQ(session.state(), mps::host::SessionState::Dead);
	EXPECT_EQ(deadCount, 1);
}
