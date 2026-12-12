#include "client_session.hpp"

#include <QCoreApplication>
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
