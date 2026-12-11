#include "shell_app.hpp"

#include "tab_strip.hpp"

#include <QApplication>
#include <QCoreApplication>
#include <QCursor>
#include <QDragEnterEvent>
#include <QDragMoveEvent>
#include <QDropEvent>
#include <QEasingCurve>
#include <QEvent>
#include <QEventLoop>
#include <QGuiApplication>
#include <QKeyEvent>
#include <QLocalSocket>
#include <QMetaType>
#include <QMimeData>
#include <QPainter>
#include <QPainterPath>
#include <QParallelAnimationGroup>
#include <QPropertyAnimation>
#include <QScreen>
#include <QSize>
#include <QTimer>
#include <QUuid>
#include <QWidget>

#include <algorithm>

#ifdef Q_OS_WIN
#include <windows.h>
#endif

namespace mps::host
{
	ShellApp::ShellApp(QString clientExe, QString endpointPrefix, QObject* parent)
		: QObject(parent)
		, m_clientExe(std::move(clientExe))
	{
		qRegisterMetaType<mps::theme::Scheme>();

		m_token = QUuid::createUuid().toString(QUuid::WithoutBraces);
		const QString prefix = endpointPrefix.isEmpty() ? QStringLiteral("mps") : endpointPrefix;
		m_endpoint = QStringLiteral("%1-%2").arg(prefix, m_token);
		m_server = new QLocalServer(this);
		QLocalServer::removeServer(m_endpoint);
		if (!m_server->listen(m_endpoint))
		{
			qWarning("Failed to listen on %s", qPrintable(m_endpoint));
		}
		connect(m_server, &QLocalServer::newConnection, this, &ShellApp::onNewConnection);

		m_drag = new TabDragController(this);
	}

	ShellApp::~ShellApp()
	{
		delete m_drag;
		m_drag = nullptr;
	}

	ShellWindow* ShellApp::createShell(QPoint pos, QSize size, bool showNow)
	{
		auto shell = std::make_unique<ShellWindow>(this);
		auto* raw = shell.get();
		raw->setWindowTitle(m_shellWindowTitle);
		if (m_homeContentFactory)
		{
			raw->setHomeContent(m_homeContentFactory(raw));
		}
		bindShell(raw);
		if (size.isValid() && size.width() > 200 && size.height() > 150)
		{
			raw->resize(size);
		}
		if (!pos.isNull())
		{
			raw->move(pos);
		}
		if (showNow)
		{
			raw->show();
		}
		m_shells.push_back(std::move(shell));
		return raw;
	}

	void ShellApp::bindShell(ShellWindow* shell)
	{
		connect(shell, &ShellWindow::tabCloseRequested, this,
				[this](qint64 tabId)
				{
					closeTab(tabId);
				});
		connect(shell, &ShellWindow::tabActivated, this,
				[this, shell](qint64 tabId)
				{
					activateTab(shell, tabId);
				});
		connect(shell, &ShellWindow::tabTearOutRequested, this,
				[this, shell](qint64 tabId, QRect geom)
				{
					tearOutTab(shell, tabId, geom);
				});
		connect(shell, &ShellWindow::shellCloseRequested, this, &ShellApp::closeShell);
		connect(shell, &ShellWindow::dropIndicatorsClearRequested, this, &ShellApp::clearAllDropIndicators);
		connect(shell, &ShellWindow::terminateSessionRequested, this, &ShellApp::terminateSession);

		shell->installStripDropFilter(this);
	}

	void ShellApp::clearAllDropIndicators()
	{
		for (auto& shell : m_shells)
		{
			if (shell)
			{
				shell->clearDropInsertIndicator();
			}
		}
	}

	void ShellApp::clearAllTabYieldPreviews(bool keepDragTabHidden)
	{
		for (auto& shell : m_shells)
		{
			if (shell)
			{
				shell->clearTabYieldPreview(keepDragTabHidden);
			}
		}
	}

	ShellWindow* ShellApp::shellFromStripDropTarget(QObject* watched) const
	{
		if (auto* shell = qobject_cast<ShellWindow*>(watched))
		{
			return shell;
		}
		for (const auto& shell : m_shells)
		{
			if (shell && shell->isStripDropTarget(watched))
			{
				return shell.get();
			}
		}
		return nullptr;
	}

	bool ShellApp::eventFilter(QObject* watched, QEvent* event)
	{
		// Esc during tab drag → cancel (browser-style), do not tear out.
		// Note: on Windows, OLE DnD often swallows KeyPress; see pollEscapeCancel_().
		if (m_drag->m_dragActive && (event->type() == QEvent::KeyPress || event->type() == QEvent::ShortcutOverride))
		{
			auto* ke = static_cast<QKeyEvent*>(event);
			if (ke->key() == Qt::Key_Escape)
			{
				if (m_drag->m_dragAutoMerged)
				{
					return false; // abort OLE only; merge already committed
				}
				if (!m_drag->m_dragCancelled)
				{
					m_drag->m_dragCancelled = true;
					m_drag->startGhostSnapBack();
				}
				return false; // let QDrag / OLE also abort
			}
		}

		// Caption strip still uses ShellWindow's own filter for system-move.
		if (event->type() == QEvent::MouseButtonPress)
		{
			return QObject::eventFilter(watched, event);
		}

		auto* shell = shellFromStripDropTarget(watched);
		const bool fromSink = m_drag->isDragDropSink(watched);
		if (!shell && !fromSink)
		{
			return QObject::eventFilter(watched, event);
		}

		if (event->type() == QEvent::DragLeave)
		{
			// Do not clear yield here: Qt often sends DragLeave immediately before Drop,
			// and clearing would lose the insert index / reopen the gap under the ghost.
			if (shell)
			{
				shell->clearDropInsertIndicator();
			}
			return false;
		}

		if (event->type() == QEvent::DragEnter || event->type() == QEvent::DragMove)
		{
			auto* de = static_cast<QDragMoveEvent*>(event);
			if (!de->mimeData()->hasFormat(QString::fromUtf8(kTabMimeType)))
			{
				return false;
			}
			// Magnetic merge already committed: the 200 ms settle animation owns
			// the source window. Letting OLE moves keep chasing the cursor makes
			// slow approaches visibly fight the animation.
			if (m_drag->m_dragAutoMerged || m_drag->m_autoMergeAnimActive)
			{
				de->accept();
				return true;
			}
			// OLE DragMove can run without the 16 ms timer (Windows modal drag
			// loop). Whole-shell must detach here, otherwise the target preview
			// branch is never reached and no yield gap opens while dragging.
			if (m_drag->m_dragMoveWholeShell && m_drag->m_dragActive)
			{
				m_drag->m_tearOutDetached = true;
			}
			QPoint dropGlobal = QCursor::pos();
			if (auto* w = qobject_cast<QWidget*>(watched))
			{
				dropGlobal = w->mapToGlobal(de->position().toPoint());
			}
			const qint64 tabId = de->mimeData()->data(QString::fromUtf8(kTabMimeType)).toLongLong();
			const int guestW = m_drag->m_dragTabWidth > 0
								   ? m_drag->m_dragTabWidth
								   : (m_drag->m_tabDragGhost ? m_drag->m_tabDragGhost->contentSize().width()
															 : tab_strip::kTabButtonFallbackWidth);
			const int hotX = m_drag->m_tabGhostHotSpot.x() - (m_drag->m_tabDragGhost ? m_drag->m_tabDragGhost->contentOrigin().x() : 0);

			// Whole-shell tear-out / cursor sink: resolve merge by strip geometry.
			if (fromSink || (m_drag->m_dragMoveWholeShell && m_drag->m_tearOutDetached))
			{
				const QPoint g = QCursor::pos();
				// Keep the shell under the cursor on every OLE move (not only the 16ms
				// timer) so the pointer never drifts onto a non-accepting widget.
				if (m_drag->m_dragMoveWholeShell && m_drag->m_dragSource && m_drag->m_tearOutDetached)
				{
					const QPoint topLeft = g - m_drag->m_dragWindowHotSpot;
					if (m_drag->m_dragSource->frameGeometry().topLeft() != topLeft)
					{
						m_drag->m_dragSource->move(topLeft);
					}
				}
				ShellWindow* zone = previewZoneShellAtGlobal();
				for (auto& s : m_shells)
				{
					if (!s)
					{
						continue;
					}
					if (zone && s.get() == zone)
					{
						continue;
					}
					s->clearDropInsertIndicator();
					if (s.get() == m_drag->m_dragSource && m_drag->m_tearOutDetached && !m_drag->m_dragMoveWholeShell
						&& m_drag->m_dragTabId != 0)
					{
						// Keep the source gap; the tab itself stays hidden.
						s->setTabDragHidden(m_drag->m_dragTabId, true);
					}
					else
					{
						s->clearTabYieldPreview(/*keepDragTabHidden=*/s.get() == m_drag->m_dragSource && !m_drag->m_dragMoveWholeShell);
					}
				}
				if (!zone || zone == m_drag->m_dragSource)
				{
					// Only a whole-shell drag keeps its sole tab visible. A normal
					// tab drag also reaches this branch via the drop sink; unhiding
					// there fights collapseTornOutTabSlot every frame (visible tab
					// flicker at the source strip).
					if (m_drag->m_dragMoveWholeShell && m_drag->m_dragSource && m_drag->m_dragTabId != 0)
					{
						m_drag->m_dragSource->beginTabStripUpdate();
						m_drag->m_dragSource->setTabDragHidden(m_drag->m_dragTabId, false);
						m_drag->m_dragSource->endTabStripUpdate();
					}
					// Accept MoveAction (not IgnoreAction): Windows OLE shows the
					// forbidden cursor for ignored drops even with a custom Ignore pixmap.
					de->setDropAction(Qt::MoveAction);
					de->accept();
					return true;
				}
				// No preview face is parked on the target; keep the source tab
				// visible until the merge commits.
				zone->clearDropInsertIndicator();
				zone->previewTabYieldAtCursor(tabId, dropGlobal, guestW, hotX);
				m_drag->showDragDropSink(false);
				if (m_drag->m_tabDragGhost)
				{
					m_drag->m_tabDragGhost->hide();
				}
				de->setDropAction(Qt::MoveAction);
				de->accept();
				if (m_drag->m_dragMoveWholeShell)
				{
					m_drag->tryCommitMagneticAutoMerge();
				}
				return true;
			}

			// Only one shell shows strip feedback at a time.
			for (auto& s : m_shells)
			{
				if (!s || s.get() == shell)
				{
					continue;
				}
				s->clearDropInsertIndicator();
				s->clearTabYieldPreview();
			}

			if (m_drag->m_dragSource && shell == m_drag->m_dragSource && tabId == m_drag->m_dragTabId)
			{
				if (m_drag->m_tearOutDetached)
				{
					// Keep the source gap and update it on every OLE move; collapsing
					// here made the gap close/open only as the 16 ms timer caught up.
					m_drag->m_dragSource->setTabDragHidden(tabId, true);
					m_drag->m_dragSource->previewTabYieldAtCursor(tabId, QCursor::pos(), 0, hotX);
					m_drag->showDragDropSink(false);
					if (m_drag->m_tabDragGhost)
					{
						m_drag->m_tabDragGhost->hide();
					}
					de->setDropAction(Qt::MoveAction);
					de->accept();
					return true;
				}
				shell->previewTabYieldAtCursor(tabId, QCursor::pos(), 0, hotX);
				m_drag->showDragDropSink(false);
				if (m_drag->m_tabDragGhost)
				{
					m_drag->m_tabDragGhost->hide();
				}
			}
			else
			{
				if (m_drag->m_dragSource && m_drag->m_dragSource != shell)
				{
					if (m_drag->m_tearOutDetached && !m_drag->m_dragMoveWholeShell)
					{
						m_drag->m_dragSource->setTabDragHidden(tabId, true);
					}
					else
					{
						m_drag->m_dragSource->clearTabYieldPreview(/*keepDragTabHidden=*/!m_drag->m_dragMoveWholeShell);
					}
				}
				// Merge target: live tab yield, not only a blue bar.
				shell->clearDropInsertIndicator();
				shell->previewTabYieldAtCursor(tabId, dropGlobal, guestW, hotX);
				m_drag->showDragDropSink(false);
				if (m_drag->m_tabDragGhost)
				{
					m_drag->m_tabDragGhost->hide();
				}
				if (m_drag->m_tearOutPreview)
				{
					m_drag->m_tearOutPreview->hide();
				}
				if (m_drag->m_dragMoveWholeShell)
				{
					m_drag->tryCommitMagneticAutoMerge();
				}
			}
			de->acceptProposedAction();
			return true;
		}
		if (event->type() == QEvent::Drop)
		{
			auto* de = static_cast<QDropEvent*>(event);
			if (!de->mimeData()->hasFormat(QString::fromUtf8(kTabMimeType)))
			{
				return false;
			}
			if (m_drag->m_dragAutoMerged || m_drag->m_dragDropHandled)
			{
				de->acceptProposedAction();
				return true;
			}
			const qint64 tabId = de->mimeData()->data(QString::fromUtf8(kTabMimeType)).toLongLong();
			QPoint dropGlobal = QCursor::pos();
			if (auto* w = qobject_cast<QWidget*>(watched))
			{
				dropGlobal = w->mapToGlobal(de->position().toPoint());
			}

			ShellWindow* dropShell = shell;
			if (fromSink || (m_drag->m_dragMoveWholeShell && m_drag->m_tearOutDetached))
			{
				ShellWindow* zone = previewZoneShellAtGlobal();
				if (zone)
				{
					// Source or other strip under the cursor: fall through to
					// reorder / merge. (Previously zone==source tore out again.)
					dropShell = zone;
				}
				else
				{
					const QPoint releasePos = QCursor::pos();
					// Spec §5.2: release over min/max/close → cancel (restore), not keep.
					if (tab_strip::shouldCancelTearOutOverWindowButtons(isReleaseOverWindowButtons(releasePos)))
					{
						clearAllDropIndicators();
						clearAllTabYieldPreviews();
						if (m_drag->m_dragSource && shellStillAlive(m_drag->m_dragSource) && m_drag->m_dragSourceSavedGeometry.isValid())
						{
							m_drag->m_dragSource->setGeometry(m_drag->m_dragSourceSavedGeometry);
							m_drag->m_dragSource->setWindowOpacity(1.0);
							m_drag->m_dragSource->healRenderSurface();
						}
						noteTabDragDropHandled();
						de->acceptProposedAction();
						return true;
					}
					// Dragged to the screen's top edge: maximize (Aero-snap style).
					// Strip merge (resolved above) always wins over snapping.
					if (m_drag->m_dragSource && shellStillAlive(m_drag->m_dragSource)
						&& dragSnapZoneAt(releasePos).zone == snap::Zone::Maximize)
					{
						clearAllDropIndicators();
						clearAllTabYieldPreviews();
						if (m_drag->m_dragMoveWholeShell)
						{
							m_drag->m_dragSource->setWindowOpacity(1.0);
							m_drag->m_dragSource->healRenderSurface();
							m_drag->m_dragSource->showMaximized();
						}
						else
						{
							noteTearOutMaximizeNext();
							tearOutTab(m_drag->m_dragSource, m_drag->m_dragTabId, {});
						}
						noteTabDragDropHandled();
						de->acceptProposedAction();
						return true;
					}
					if (!m_drag->m_dragMoveWholeShell && m_drag->m_dragSource && m_drag->m_dragTabId != 0)
					{
						clearAllDropIndicators();
						const QRect geom = tearOutPreviewGeometry();
						noteTabDragDropHandled();
						tearOutTab(m_drag->m_dragSource, m_drag->m_dragTabId, geom);
						de->acceptProposedAction();
						return true;
					}
					// Whole-shell: no other strip — keep the moved shell as-is.
					clearAllDropIndicators();
					clearAllTabYieldPreviews();
					noteTabDragDropHandled();
					de->acceptProposedAction();
					return true;
				}
			}

			// Guest merges resolve the final slot from the release cursor: the live
			// yield order may be deliberately lagging behind by the dead zone.
			const bool guestDrop = m_drag->m_dragSource && m_drag->m_dragSource != dropShell;
			int insertIndex = guestDrop ? dropShell->tabInsertIndexAt(dropGlobal) : dropShell->yieldInsertIndex();
			if (insertIndex < 0)
			{
				insertIndex = dropShell->tabInsertIndexAt(dropGlobal);
			}
			// Capture before clears — yield layout must not be required after this.
			const int mergeIndex = insertIndex;
			auto* source = shellForTab(tabId);
			if (!source)
			{
				clearAllDropIndicators();
				clearAllTabYieldPreviews();
				de->acceptProposedAction();
				return true;
			}
			if (source == dropShell)
			{
				// The yield dead zone may intentionally lag behind the cursor.
				// Only commit it when it matches the release slot; otherwise use
				// the cursor-derived index so a local reorder never lands one slot off.
				const int cursorIndex = dropShell->tabInsertIndexAt(dropGlobal);
				const bool yieldMatches = dropShell->hasTabYieldPreview() && dropShell->yieldInsertIndex() == cursorIndex;
				if (!(yieldMatches && dropShell->commitTabYieldPreview()))
				{
					clearAllDropIndicators();
					clearAllTabYieldPreviews();
					dropShell->moveTab(tabId, cursorIndex);
				}
				else
				{
					clearAllDropIndicators();
				}
				noteTabDragDropHandled();
				de->acceptProposedAction();
				return true;
			}
			clearAllDropIndicators();
			mergeTab(tabId, dropShell, mergeIndex);
			noteTabDragDropHandled();
			de->acceptProposedAction();
			return true;
		}
		return QObject::eventFilter(watched, event);
	}

	void ShellApp::registerClientLauncher(const QString& appName, const QString& exePath)
	{
		if (appName.isEmpty() || exePath.isEmpty())
		{
			return;
		}
		m_clientLaunchers.insert(appName, exePath);
	}

	qint64 ShellApp::findTabIdForApp(const QString& appName) const
	{
		ClientSession* session = m_sessionsByAppName.value(appName, nullptr);
		if (!session || session->isDead())
		{
			return 0;
		}
		for (auto it = m_tabToShell.constBegin(); it != m_tabToShell.constEnd(); ++it)
		{
			ShellWindow* shell = it.value();
			if (!shell)
			{
				continue;
			}
			for (const auto& t : shell->tabs())
			{
				if (t.session == session && t.tabId == it.key())
				{
					return t.tabId;
				}
			}
		}
		return 0;
	}

	void ShellApp::invokeOnTab(qint64 tabId, const QString& method, const QByteArray& params, ClientSession::InvokeCallback callback)
	{
		if (tabId == 0 || method.isEmpty())
		{
			if (callback)
			{
				callback(false, {}, QStringLiteral("invalid invoke target"));
			}
			return;
		}
		ShellWindow* shell = m_tabToShell.value(tabId, nullptr);
		if (!shell)
		{
			if (callback)
			{
				callback(false, {}, QStringLiteral("tab not found"));
			}
			return;
		}
		for (const auto& t : shell->tabs())
		{
			if (t.tabId == tabId && t.session && !t.session->isDead())
			{
				t.session->sendInvoke(method, params, tabId, std::move(callback));
				return;
			}
		}
		if (callback)
		{
			callback(false, {}, QStringLiteral("no live session for tab"));
		}
	}

	void ShellApp::setTabTitle(qint64 tabId, const QString& title)
	{
		if (tabId == 0 || tabId == kHomeTabId || title.isEmpty())
		{
			return;
		}
		if (ShellWindow* shell = m_tabToShell.value(tabId, nullptr))
		{
			shell->setTabTitle(tabId, title);
		}
	}

	QString ShellApp::resolveClientExe(const QString& appName) const
	{
		if (!appName.isEmpty())
		{
			const auto it = m_clientLaunchers.constFind(appName);
			if (it != m_clientLaunchers.cend() && !it.value().isEmpty())
			{
				return it.value();
			}
		}
		return m_clientExe;
	}

	void ShellApp::createClientOn(ShellWindow* shell)
	{
		createClientOnWithExe(shell, m_clientExe);
	}

	void ShellApp::createClientOn(ShellWindow* shell, const QString& appName)
	{
		if (!appName.isEmpty())
		{
			if (ClientSession* existing = m_sessionsByAppName.value(appName, nullptr))
			{
				if (existing && existing->isDead())
				{
					m_sessionsByAppName.remove(appName);
					m_sessionToAppName.remove(existing);
					existing = nullptr;
				}
				if (existing)
				{
					if (existing->helloSeen())
					{
						requestContentViewOnSession(existing, shell);
						return;
					}
					// Same kind still handshaking: remember the request and flush it
					// on HelloOk instead of dropping the user's second document.
					m_pendingLaunches.push_back(LaunchRequest{appName, shell});
					return;
				}
			}
		}
		createClientOnWithExe(shell, resolveClientExe(appName), appName);
	}

	void ShellApp::requestContentViewOnSession(ClientSession* session, ShellWindow* shell)
	{
		if (!session || session->isDead())
		{
			return;
		}
		const int m = m_nextContentIndex[session->instanceIndex()]++;
		const qint64 tabId = m_nextTabId++;
		const QString title = makeTitle(session, m);
		if (shell)
		{
			m_pendingTabShell.insert(tabId, shell);
		}
		if (tab_strip::shouldDeferCreateDuringDrag(m_drag->m_dragActive))
		{
			m_deferredCreatesDuringDrag.push_back(DeferredCreate{session, tabId, title, shell});
			return;
		}
		if (shell)
		{
			m_pendingFirstShell.insert(session, shell);
		}
		session->requestCreateContentView(tabId, title);
	}

	void ShellApp::createClientOnWithExe(ShellWindow* shell, const QString& clientExe, const QString& appName)
	{
		if (m_clientLaunchInFlight)
		{
			m_pendingLaunches.push_back(LaunchRequest{appName, shell});
			return;
		}
		if (clientExe.isEmpty())
		{
			qWarning("ShellApp: no Client executable to launch");
			emit clientLaunchFailed(appName, QStringLiteral("no client executable configured"));
			return;
		}
		m_clientLaunchInFlight = true;
		const int instanceIndex = m_nextInstanceIndex++;
		m_nextContentIndex[instanceIndex] = 1;
		auto session = std::make_unique<ClientSession>(instanceIndex, m_endpoint, m_requestNewContentViewMethod, this);
		auto* raw = session.get();
		if (!appName.isEmpty())
		{
			m_sessionsByAppName.insert(appName, raw);
			m_sessionToAppName.insert(raw, appName);
		}
		m_pendingFirstShell.insert(raw, shell);
		connect(raw, &ClientSession::sessionHelloOk, this, &ShellApp::onSessionHelloOk);
		connect(raw, &ClientSession::contentViewReady, this, &ShellApp::onContentViewReady);
		connect(raw, &ClientSession::contentViewClosed, this, &ShellApp::onContentViewClosed);
		connect(raw, &ClientSession::sessionDead, this, &ShellApp::onSessionDead);
		connect(raw, &ClientSession::sessionUnhealthy, this, &ShellApp::onSessionUnhealthy);
		connect(raw, &ClientSession::sessionHealthy, this, &ShellApp::onSessionHealthy);
		connect(raw, &ClientSession::themeSetRequested, this, &ShellApp::onThemeSetRequested);
		connect(raw, &ClientSession::tabTitleChanged, this,
				[this](ClientSession* /*session*/, qint64 tabId, const QString& title)
				{
					setTabTitle(tabId, title);
				});
		connect(raw, &ClientSession::createContentViewRequested, this,
				[this](ClientSession* session, qint64 sourceTabId)
				{
					const int m = m_nextContentIndex[session->instanceIndex()]++;
					const qint64 tabId = m_nextTabId++;
					const QString title = makeTitle(session, m);
					// Prefer the shell that hosts the content where the user clicked.
					ShellWindow* shell = shellForTab(sourceTabId);
					if (!shell)
					{
						// Fallback: any shell that already hosts this session (prefer last match).
						for (auto& s : m_shells)
						{
							for (const auto& t : s->tabs())
							{
								if (t.session == session)
								{
									shell = s.get();
								}
							}
						}
					}
					if (!shell && !m_shells.empty())
					{
						shell = m_shells.back().get();
					}
					// Spec S5: do not CreateSubWindow while a tear-out drag is in flight.
					if (tab_strip::shouldDeferCreateDuringDrag(m_drag->m_dragActive))
					{
						m_deferredCreatesDuringDrag.push_back(DeferredCreate{session, tabId, title, shell});
						return;
					}
					if (shell)
					{
						m_pendingFirstShell.insert(session, shell);
					}
					session->requestCreateContentView(tabId, title);
				});
		// Register before start(): a synchronous FailedToStart drives onSessionDead
		// re-entrantly, which must find the session in m_sessions to deleteLater it
		// (otherwise a dead session lingers in the container). After push_back the
		// local unique_ptr is moved-from; only raw may be used.
		m_sessions.push_back(std::move(session));
		raw->startClientProcess(clientExe, m_token);
	}

	void ShellApp::onNewConnection()
	{
		while (m_server->hasPendingConnections())
		{
			auto* sock = m_server->nextPendingConnection();
			// Attach to the newest session still without a socket.
			ClientSession* target = nullptr;
			for (auto it = m_sessions.rbegin(); it != m_sessions.rend(); ++it)
			{
				if (!(*it)->channel())
				{
					target = it->get();
					break;
				}
			}
			if (!target)
			{
				sock->abort();
				sock->deleteLater();
				continue;
			}
			target->attachSocket(sock);
		}
	}

	void ShellApp::onSessionHelloOk(ClientSession* session)
	{
		m_clientLaunchInFlight = false;
		// Push SSOT skin before the first CreateSubWindow so the Client content view is born correct.
		pushThemeToSession(session);
		onSessionReady(session);
		// Drain requests queued during the handshake. Same-app opens go straight
		// to this session; at most one *new* process is started, preserving the
		// single-handshake invariant that onNewConnection relies on.
		startNextPendingLaunch();
	}

	void ShellApp::startNextPendingLaunch()
	{
		while (!m_clientLaunchInFlight && !m_pendingLaunches.isEmpty())
		{
			const int before = m_pendingLaunches.size();
			const LaunchRequest request = m_pendingLaunches.takeFirst();
			if (request.shell.isNull())
			{
				continue;
			}
			createClientOn(request.shell.data(), request.appName);
			if (m_clientLaunchInFlight)
			{
				break;
			}
			// Re-queued because that app is still handshaking: stop here; its
			// HelloOk will drain the queue again.
			if (m_pendingLaunches.size() >= before)
			{
				break;
			}
		}
	}

	void ShellApp::onSessionReady(ClientSession* session)
	{
		auto* shell = m_pendingFirstShell.value(session, nullptr);
		if (!shell)
		{
			return;
		}
		const int m = m_nextContentIndex[session->instanceIndex()]++;
		const qint64 tabId = m_nextTabId++;
		const QString title = makeTitle(session, m);
		if (shell)
		{
			m_pendingTabShell.insert(tabId, shell);
		}
		session->requestCreateContentView(tabId, title);
	}

	void ShellApp::setScheme(mps::theme::Scheme scheme, ThemeOrigin origin)
	{
		// Accept all four wire values (light/dark/hc/system); never downgrade to
		// Light. SystemResolved always pushes the resolved value to Clients even if
		// it equals the current scheme (entering follow-system must sync once).
		if (m_scheme == scheme && origin != ThemeOrigin::SystemResolved)
		{
			return;
		}
		m_scheme = scheme;
		// Demo applies QTE synchronously first so QPalette matches the new scheme,
		// then chrome stylesheets are rebuilt from the updated palette.
		emit schemeChanged(scheme, origin);
		for (auto& shell : m_shells)
		{
			if (shell)
			{
				shell->applyThemeChrome();
			}
		}
		if (origin != ThemeOrigin::Startup)
		{
			broadcastTheme(scheme);
		}
	}

	void ShellApp::onThemeSetRequested(ClientSession* /*session*/, mps::theme::Scheme scheme)
	{
		setScheme(scheme, ThemeOrigin::ClientRequest);
	}

	void ShellApp::pushThemeToSession(ClientSession* session)
	{
		if (!session)
		{
			return;
		}
		session->pushThemeScheme(mps::theme::toParams(m_scheme));
	}

	void ShellApp::broadcastTheme(mps::theme::Scheme scheme)
	{
		const QByteArray params = mps::theme::toParams(scheme);
		for (auto& session : m_sessions)
		{
			if (session && !session->isDead())
			{
				session->pushThemeScheme(params);
			}
		}
	}

	void ShellApp::onContentViewReady(ClientSession* session, qint64 tabId, QString title, quintptr wid)
	{
		if (m_cancelledTabs.remove(tabId))
		{
			// The requesting window closed while this create was in flight.
			session->requestClose(tabId);
			return;
		}
		ShellWindow* shell = m_pendingTabShell.take(tabId);
		if (!shell)
		{
			shell = m_pendingFirstShell.take(session);
		}
		if (!shell)
		{
			// Additional window without pending: prefer shell that already hosts this session
			// (last match — closer to tear-out target than shells_.front()).
			for (auto& s : m_shells)
			{
				for (const auto& t : s->tabs())
				{
					if (t.session == session)
					{
						shell = s.get();
					}
				}
			}
		}
		if (!shell && !m_shells.empty())
		{
			shell = m_shells.back().get();
		}
		if (!shell)
		{
			return;
		}
		TabInfo info;
		info.sessionId = session->sessionId();
		info.tabId = tabId;
		info.instanceIndex = session->instanceIndex();
		info.title = title;
		info.session = session;
		info.unhealthy = session->isUnhealthy();
		// Content index from a trailing `-File{n}` / `-Tab{n}` suffix.
		const auto parts = title.split(QLatin1Char('-'));
		if (!parts.isEmpty())
		{
			const QString& last = parts.last();
			if (last.startsWith(QStringLiteral("File")))
			{
				info.contentIndex = last.mid(4).toInt();
			}
			else if (last.startsWith(QStringLiteral("Tab")))
			{
				info.contentIndex = last.mid(3).toInt();
			}
		}
		if (!shell->embedContainer() || !wid)
		{
			session->requestClose(tabId);
			return;
		}
		shell->embedContainer()->bind(tabId, wid);
		if (!shell->embedContainer()->has(tabId))
		{
			// Invalid / dead HWND — do not leave a permanent Home-only client tab.
			session->requestClose(tabId);
			return;
		}
		m_tabToShell.insert(tabId, shell);
		shell->addTab(info);
		m_sessionEverReady.insert(session);
		session->notifyReattachment(shell->shellId());
		const QString appName = m_sessionToAppName.value(session);
		if (!appName.isEmpty())
		{
			emit appContentViewReady(appName, tabId);
		}
	}

	void ShellApp::onContentViewClosed(ClientSession* session, qint64 tabId)
	{
		Q_UNUSED(session);
		m_pendingTabShell.remove(tabId);
		m_cancelledTabs.remove(tabId);
		if (auto* shell = m_tabToShell.take(tabId))
		{
			shell->removeTab(tabId);
			destroyShellIfEmpty(shell);
		}
	}

	void ShellApp::onSessionDead(ClientSession* session)
	{
		if (!session)
		{
			return;
		}
		const QString appName = m_sessionToAppName.value(session);
		// A death before the first ContentView ever became ready is a launch
		// failure, not a mid-session crash (which keeps the fault page).
		const bool launchFailure = !m_sessionEverReady.contains(session);
		m_sessionEverReady.remove(session);
		m_clientLaunchInFlight = false;
		// Requests queued for this Client can never be fulfilled by it.
		m_pendingLaunches.erase(std::remove_if(m_pendingLaunches.begin(), m_pendingLaunches.end(),
											   [&](const LaunchRequest& r)
											   {
												   return r.appName == appName;
											   }),
								m_pendingLaunches.end());
		// Disconnect further death signals — process finished + socket disconnect both fire.
		session->disconnect(this);

		// Keep Host tabs and show a fault page (Chrome-style) instead of silently
		// stripping them — the user closes when ready.
		for (auto& shell : m_shells)
		{
			if (shell)
			{
				shell->markSessionCrashed(session);
			}
		}
		m_pendingFirstShell.remove(session);
		m_sessionToAppName.remove(session);
		for (auto it = m_sessionsByAppName.begin(); it != m_sessionsByAppName.end();)
		{
			if (it.value() == session)
			{
				it = m_sessionsByAppName.erase(it);
			}
			else
			{
				++it;
			}
		}
		m_deferredCreatesDuringDrag.erase(std::remove_if(m_deferredCreatesDuringDrag.begin(), m_deferredCreatesDuringDrag.end(),
														 [&](const DeferredCreate& d)
														 {
															 return d.session == session;
														 }),
										  m_deferredCreatesDuringDrag.end());
		// Do NOT destroy the session here: onSessionDead is emitted synchronously
		// from ClientSession::markDead(), which can be running inside
		// EnvelopeChannel::onReadyRead. deleteLater keeps the channel alive until
		// the current call stack has unwound.
		const auto it = std::find_if(m_sessions.begin(), m_sessions.end(),
									 [&](const std::unique_ptr<ClientSession>& p)
									 {
										 return p.get() == session;
									 });
		if (it != m_sessions.end())
		{
			ClientSession* dead = it->release();
			m_sessions.erase(it);
			dead->deleteLater();
		}
		if (launchFailure)
		{
			emit clientLaunchFailed(appName, QStringLiteral("client exited before first content view"));
		}
		if (!m_shells.empty())
		{
			startNextPendingLaunch();
		}
	}

	void ShellApp::onSessionUnhealthy(ClientSession* session)
	{
		if (!session)
		{
			return;
		}
		for (auto& shell : m_shells)
		{
			if (shell)
			{
				shell->setSessionUnhealthy(session, true);
			}
		}
	}

	void ShellApp::onSessionHealthy(ClientSession* session)
	{
		if (!session)
		{
			return;
		}
		for (auto& shell : m_shells)
		{
			if (shell)
			{
				shell->setSessionUnhealthy(session, false);
			}
		}
	}

	void ShellApp::terminateSession(ClientSession* session)
	{
		if (!session || session->isDead())
		{
			return;
		}
		session->terminateProcess();
	}

	void ShellApp::closeShell(ShellWindow* shell)
	{
		if (!shell)
		{
			return;
		}
		const auto tabs = shell->tabs();
		for (const auto& t : tabs)
		{
			if (t.isHome)
			{
				continue;
			}
			m_tabToShell.remove(t.tabId);
			shell->releaseEmbedTrackingForTab(t.tabId);
			shell->removeTab(t.tabId);
			if (t.session)
			{
				t.session->requestClose(t.tabId);
			}
		}

		// Drop every deferred request that points at this window BEFORE it is
		// deleted; otherwise a late SubWindowAdded would dereference a dead
		// ShellWindow.
		for (auto it = m_pendingFirstShell.begin(); it != m_pendingFirstShell.end();)
		{
			if (it.value() == shell)
			{
				it = m_pendingFirstShell.erase(it);
			}
			else
			{
				++it;
			}
		}
		for (auto it = m_pendingTabShell.begin(); it != m_pendingTabShell.end();)
		{
			if (it.value().isNull() || it.value().data() == shell)
			{
				m_cancelledTabs.insert(it.key());
				it = m_pendingTabShell.erase(it);
			}
			else
			{
				++it;
			}
		}
		m_deferredCreatesDuringDrag.erase(std::remove_if(m_deferredCreatesDuringDrag.begin(), m_deferredCreatesDuringDrag.end(),
														 [&](const DeferredCreate& d)
														 {
															 return d.preferredShell == shell;
														 }),
										  m_deferredCreatesDuringDrag.end());
		m_pendingLaunches.erase(std::remove_if(m_pendingLaunches.begin(), m_pendingLaunches.end(),
											   [&](const LaunchRequest& r)
											   {
												   return r.shell.isNull() || r.shell.data() == shell;
											   }),
								m_pendingLaunches.end());

		// Drop from ownership list before force-close.
		for (auto it = m_shells.begin(); it != m_shells.end(); ++it)
		{
			if (it->get() == shell)
			{
				ShellWindow* raw = it->release();
				m_shells.erase(it);
				raw->forceClose();
				raw->deleteLater();
				break;
			}
		}

		if (m_shells.empty())
		{
			QCoreApplication::quit();
		}
	}

	void ShellApp::closeTab(qint64 tabId)
	{
		if (tabId == kHomeTabId)
		{
			return;
		}
		auto* shell = m_tabToShell.value(tabId, nullptr);
		if (!shell)
		{
			return;
		}
		ClientSession* session = nullptr;
		for (const auto& t : shell->tabs())
		{
			if (t.tabId == tabId)
			{
				session = t.session;
				break;
			}
		}
		if (session)
		{
			session->requestClose(tabId);
		}
		else
		{
			// Orphan tab (no session): drop locally.
			m_tabToShell.remove(tabId);
			shell->removeTab(tabId);
			destroyShellIfEmpty(shell);
		}
	}

	void ShellApp::activateTab(ShellWindow* shell, qint64 tabId)
	{
		shell->setActiveTab(tabId);
	}

	void ShellApp::tearOutTab(ShellWindow* source, qint64 tabId, QRect suggestedGeometry)
	{
		m_drag->tearOutTab(source, tabId, suggestedGeometry);
	}

	void ShellApp::mergeTab(qint64 tabId, ShellWindow* target, int insertIndex)
	{
		m_drag->mergeTab(tabId, target, insertIndex);
	}

	ShellWindow* ShellApp::shellForTab(qint64 tabId) const
	{
		return m_tabToShell.value(tabId, nullptr);
	}

	ShellWindow* ShellApp::shellAtGlobal(QPoint globalPos) const
	{
		for (const auto& shell : m_shells)
		{
			if (shell && shell->isVisible() && shell->frameGeometry().contains(globalPos))
			{
				return shell.get();
			}
		}
		return nullptr;
	}

	ShellWindow* ShellApp::tabDropZoneShellAtGlobal(QPoint globalPos) const
	{
		// Sole-Client whole-shell tear-out: the moving source sits under the cursor and
		// would always win hit-tests. Prefer other shells' strips so merge remains possible.
		// Multi-tab tear-out keeps the source shell still — it must remain hittable so
		// the same gesture can drag back onto the source strip (sink + re-attach).
		const bool preferOtherShell = m_drag->m_dragActive && m_drag->m_tearOutDetached && m_drag->m_dragMoveWholeShell;
		if (preferOtherShell)
		{
			// Exact strip hit first, then a wider magnetic band (Chrome-like merge aim).
			for (const auto& shell : m_shells)
			{
				if (!shell || !shell->isVisible() || shell.get() == m_drag->m_dragSource)
				{
					continue;
				}
				if (shell->isOverTabDropZone(globalPos))
				{
					return shell.get();
				}
			}
			constexpr int kMergeMagnetV = tab_strip::kMergeMagnetV;
			constexpr int kMergeMagnetH = tab_strip::kMergeMagnetH;
			for (const auto& shell : m_shells)
			{
				if (!shell || !shell->isVisible() || shell.get() == m_drag->m_dragSource)
				{
					continue;
				}
				if (shell->isNearTabDropZone(globalPos, kMergeMagnetV, kMergeMagnetH))
				{
					return shell.get();
				}
			}
			return nullptr;
		}
		for (const auto& shell : m_shells)
		{
			if (shell && shell->isVisible() && shell->isOverTabDropZone(globalPos))
			{
				return shell.get();
			}
		}
		return nullptr;
	}

	ShellWindow* ShellApp::previewZoneShellAtGlobal()
	{
		return m_drag->previewZoneShellAtGlobal();
	}

	snap::Result ShellApp::dragSnapZoneAt(QPoint globalPos) const
	{
		// Aero-snap style probe for drags that run inside the OLE DoDragDrop
		// loop, where the system never performs its own snap. Strip merge
		// always wins — callers resolve merge targets first.
		const QScreen* screen = QGuiApplication::screenAt(globalPos);
		if (!screen)
		{
			return {};
		}
		// Native Aero arms at ~1px; a few px makes the zone forgiving.
		constexpr int kSnapEdgeThickness = 12;
		return snap::zoneAt(globalPos, screen->availableGeometry(), kSnapEdgeThickness);
	}

	bool ShellApp::shouldSuppressTearOutAt(QPoint globalPos) const
	{
		// Whole-shell mode already moved the real window; "drop outside" means keep it.
		if (m_drag->m_dragMoveWholeShell && m_drag->m_tearOutDetached)
		{
			return false;
		}
		const bool overAny = tabDropZoneShellAtGlobal(globalPos) != nullptr;
		const bool nearLeave =
			m_drag->m_dragSource
			&& m_drag->m_dragSource->isNearTabDropZone(globalPos, tab_strip::kTearOutLeaveSlopV, tab_strip::kTearOutLeaveSlopH);
		return tab_strip::shouldSuppressTearOut(overAny, nearLeave);
	}

	bool ShellApp::isReleaseOverWindowButtons(QPoint globalPos) const
	{
		for (const auto& s : m_shells)
		{
			if (s && s->isOverWindowButtons(globalPos))
			{
				return true;
			}
		}
		return false;
	}

	void ShellApp::flushCreatesDeferredDuringDrag()
	{
		if (m_deferredCreatesDuringDrag.empty())
		{
			return;
		}
		const auto pending = std::move(m_deferredCreatesDuringDrag);
		m_deferredCreatesDuringDrag.clear();
		for (const auto& item : pending)
		{
			if (!item.session || item.session->isDead())
			{
				continue;
			}
			if (item.preferredShell)
			{
				m_pendingFirstShell.insert(item.session, item.preferredShell);
				m_pendingTabShell.insert(item.tabId, item.preferredShell);
			}
			item.session->requestCreateContentView(item.tabId, item.title);
		}
	}

	void ShellApp::beginTabDrag(ShellWindow* source, qint64 tabId, QPoint localHotSpot)
	{
		m_drag->beginTabDrag(source, tabId, localHotSpot);
	}

	void ShellApp::noteTabDragDropHandled()
	{
		m_drag->noteTabDragDropHandled();
	}

	void ShellApp::noteTearOutMaximizeNext()
	{
		m_drag->noteTearOutMaximizeNext();
	}

	bool ShellApp::consumeDragCancelled()
	{
		return m_drag->consumeDragCancelled();
	}

	bool ShellApp::isDragAutoMerged() const
	{
		return m_drag->m_dragAutoMerged;
	}

	bool ShellApp::isAutoMergeAnimating() const
	{
		return m_drag->m_autoMergeAnimActive;
	}

	bool ShellApp::shellStillAlive(ShellWindow* shell) const
	{
		if (!shell)
		{
			return false;
		}
		for (const auto& s : m_shells)
		{
			if (s.get() == shell)
			{
				return true;
			}
		}
		return false;
	}

	QRect ShellApp::tearOutPreviewGeometry() const
	{
		if (m_drag->m_dragMoveWholeShell && m_drag->m_dragSource)
		{
			return m_drag->m_dragSource->geometry();
		}
		if (m_drag->m_tearOutPreview && m_drag->m_tearOutPreview->isVisible())
		{
			return m_drag->m_tearOutPreview->geometry();
		}
		// Fallback: same wrap math around the tab ghost (or cursor).
		if (m_drag->m_tabDragGhost && m_drag->m_tabDragGhost->isVisible())
		{
			const QPoint o = m_drag->m_tabDragGhost->contentOrigin();
			const QRect tabContent(m_drag->m_tabDragGhost->pos() + o, m_drag->m_tabDragGhost->contentSize());
			const QRect geo = TearOutPreview::geometryForTabContent(tabContent, m_drag->m_dragPreviewSize);
			if (geo.isValid())
			{
				return geo;
			}
		}
		const QPoint pos = QCursor::pos() - m_drag->m_dragHotSpot;
		return QRect(pos, m_drag->m_dragPreviewSize);
	}

	void ShellApp::endTabDrag(bool tearOrMerge)
	{
		m_drag->endTabDrag(tearOrMerge);
	}

	void ShellApp::updateTabDragVisuals()
	{
		if (!m_drag->m_dragActive || m_drag->m_dragAutoMerged || m_drag->m_autoMergeAnimActive)
		{
			return;
		}
		m_drag->pollEscapeCancel();
		if (m_drag->m_ghostSnapBackActive)
		{
			return;
		}
		if (m_drag->m_dragCancelled)
		{
			if (m_drag->m_tearOutPreview)
			{
				m_drag->m_tearOutPreview->hide();
			}
			if (m_drag->m_snapPreview)
			{
				m_drag->m_snapPreview->hide();
			}
			clearAllDropIndicators();
			return;
		}
		const QPoint g = QCursor::pos();
		const bool overStripEarly = tabDropZoneShellAtGlobal(g) != nullptr;
		if (overStripEarly)
		{
			m_drag->showDragDropSink(false);
		}
		else
		{
			m_drag->showDragDropSink(true);
			if (auto* sink = static_cast<TabDragDropSink*>(m_drag->m_dragDropSink))
			{
				sink->follow(g);
			}
		}

		// Forbidden cursor over window min/max/close (not a drop target).
		// Whole-shell drag accepts Move everywhere under the moving window; never
		// flip to Forbidden (OLE + overlapping chrome would flash the red circle).
		const bool forbidden = !m_drag->m_dragMoveWholeShell && isReleaseOverWindowButtons(g);
		if (forbidden != m_drag->m_dragForbiddenCursor)
		{
			m_drag->m_dragForbiddenCursor = forbidden;
			if (QApplication::overrideCursor())
			{
				QApplication::changeOverrideCursor(forbidden ? Qt::ForbiddenCursor : Qt::ArrowCursor);
			}
		}

		ShellWindow* zoneShell = tabDropZoneShellAtGlobal(g);
		const bool overStrip = zoneShell != nullptr;
		const bool overSourceStrip = zoneShell != nullptr && zoneShell == m_drag->m_dragSource;
		const bool nearLeave =
			m_drag->m_dragSource
			&& m_drag->m_dragSource->isNearTabDropZone(g, tab_strip::kTearOutLeaveSlopV, tab_strip::kTearOutLeaveSlopH);

		const bool wasDetached = m_drag->m_tearOutDetached;
		if (m_drag->m_dragMoveWholeShell)
		{
			// Stay detached for the whole drag (merge is other-shell strip hover/drop).
			m_drag->m_tearOutDetached = true;
		}
		else
		{
			m_drag->m_tearOutDetached = tab_strip::nextTearOutDetached(wasDetached, overStrip, nearLeave, overSourceStrip);
		}
		// Source strip suppress is applied in the TearOutPreview transition below
		// (!wasDetached) so hide/collapse and the floating tab appear together.
		// Do not clearTabYieldPreview every frame while detached — that restores
		// the full row and fights collapseTornOutTabSlot.

		// Drag-to-top snap preview (Aero-style maximize). Strip merge feedback
		// always wins — never arm a snap zone while a strip target is under the
		// cursor. Whole-shell drags are always detached: they snap too.
		if (m_drag->m_tearOutDetached)
		{
			const snap::Result snapZone = tabDropZoneShellAtGlobal(g) != nullptr ? snap::Result{} : dragSnapZoneAt(g);
			if (snapZone.zone == snap::Zone::Maximize)
			{
				m_drag->m_snapPreview->showAt(snapZone.targetRect);
			}
			else
			{
				m_drag->m_snapPreview->hide();
			}
		}
		else
		{
			m_drag->m_snapPreview->hide();
		}

		const int contentHotX = m_drag->m_tabGhostHotSpot.x() - (m_drag->m_tabDragGhost ? m_drag->m_tabDragGhost->contentOrigin().x() : 0);

		// The tab always stays under the cursor. Window preview is an extra layer
		// while detached — never replace/hide the tab ghost for it.
		auto positionTabGhost = [&](bool pinToStrip, ShellWindow* stripShell, bool bumpZ)
		{
			if (!m_drag->m_tabDragGhost)
			{
				return;
			}
			const QPoint origin = m_drag->m_tabDragGhost->contentOrigin();
			const int contentW = m_drag->m_tabDragGhost->contentSize().width();
			int left = g.x() - m_drag->m_tabGhostHotSpot.x();
			// Free-follow: press point stays under the cursor (avoids downward bias).
			int top = g.y() - m_drag->m_tabGhostHotSpot.y();
			if (pinToStrip && stripShell)
			{
				// On strip: lock content top to the tab row; X still follows.
				top = stripShell->tabRowTopGlobal() - origin.y();
				const QRect band = stripShell->tabStripGlobalRect();
				if (band.isValid())
				{
					const int contentLeft = g.x() - contentHotX;
					const int clampedContentLeft = qBound(band.left(), contentLeft, band.right() - contentW);
					left = clampedContentLeft - origin.x();
				}
			}
			if (m_drag->m_tabDragGhost->pos() != QPoint(left, top))
			{
				m_drag->m_tabDragGhost->move(left, top);
			}
			const bool needShow = !m_drag->m_tabDragGhost->isVisible();
			if (needShow)
			{
				m_drag->m_tabDragGhost->show();
			}
			// Raising every frame fights the window preview and flickers on Win/DPI.
			if (bumpZ || needShow)
			{
				m_drag->m_tabDragGhost->raise();
			}
		};

		if (m_drag->m_dragMoveWholeShell)
		{
			if (m_drag->m_tearOutPreview)
			{
				m_drag->m_tearOutPreview->hide();
			}
			if (!m_drag->m_tearOutDetached)
			{
				if (wasDetached && m_drag->m_dragSource)
				{
					m_drag->m_dragSource->setWindowOpacity(1.0);
					m_drag->m_dragSource->healRenderSurface();
					if (m_drag->m_dragTabId != 0)
					{
						m_drag->m_dragSource->setTabDragHidden(m_drag->m_dragTabId, false);
					}
				}
				ShellWindow* stripShell = previewZoneShellAtGlobal();
				if (!stripShell)
				{
					stripShell = m_drag->m_dragSource;
				}
				// Sole Client tab stays visible on the real shell — do not run source
				// yield (that hides the only Client tab and leaves Home alone).
				if (m_drag->m_dragSource)
				{
					m_drag->m_dragSource->clearTabYieldPreview();
					if (m_drag->m_dragTabId != 0)
					{
						m_drag->m_dragSource->setTabDragHidden(m_drag->m_dragTabId, false);
					}
				}
				for (auto& s : m_shells)
				{
					if (s && s.get() != m_drag->m_dragSource)
					{
						s->clearDropInsertIndicator();
						s->clearTabYieldPreview();
					}
				}
				if (m_drag->m_tabDragGhost)
				{
					m_drag->m_tabDragGhost->hide();
				}
				return;
			}

			// Detached: move the real shell (Chrome last-tab). Capture hotspot once
			// so the window does not jump under the cursor.
			if (!wasDetached && m_drag->m_dragSource)
			{
				clearAllDropIndicators();
				m_drag->m_dragSource->clearTabYieldPreview();
				if (m_drag->m_dragTabId != 0)
				{
					m_drag->m_dragSource->setTabDragHidden(m_drag->m_dragTabId, false);
				}
				m_drag->m_dragWindowHotSpot = g - m_drag->m_dragSource->frameGeometry().topLeft();
				m_drag->m_dragSource->setWindowOpacity(0.92);
			}
			ShellWindow* otherShell = previewZoneShellAtGlobal();
			const int guestW = m_drag->m_dragTabWidth > 0 ? m_drag->m_dragTabWidth : tab_strip::kTabButtonFallbackWidth;
			if (m_drag->m_dragSource)
			{
				if (m_drag->m_dragTabId != 0)
				{
					// No preview face on the target: the source tab stays visible
					// until the merge actually commits.
					m_drag->m_dragSource->setTabDragHidden(m_drag->m_dragTabId, false);
				}
				const QPoint topLeft = g - m_drag->m_dragWindowHotSpot;
				if (m_drag->m_dragSource->frameGeometry().topLeft() != topLeft)
				{
					m_drag->m_dragSource->move(topLeft);
				}
				// Stay behind the merge target so the dest yield gap is visible.
				if (!otherShell || otherShell == m_drag->m_dragSource)
				{
					m_drag->m_dragSource->raise();
				}
			}
			if (otherShell && otherShell != m_drag->m_dragSource && m_drag->m_dragTabId != 0)
			{
				for (auto& s : m_shells)
				{
					if (s && s.get() != otherShell)
					{
						s->clearTabYieldPreview();
						s->clearDropInsertIndicator();
					}
				}
				otherShell->clearDropInsertIndicator();
				otherShell->previewTabYieldAtCursor(m_drag->m_dragTabId, g, guestW, contentHotX);
				if (m_drag->m_tabDragGhost)
				{
					m_drag->m_tabDragGhost->hide();
				}
				m_drag->tryCommitMagneticAutoMerge();
			}
			else
			{
				if (m_drag->m_tabDragGhost)
				{
					m_drag->m_tabDragGhost->hide();
				}
				for (auto& s : m_shells)
				{
					if (s && s.get() != m_drag->m_dragSource)
					{
						s->clearTabYieldPreview();
						s->clearDropInsertIndicator();
					}
				}
			}
			return;
		}

		if (!m_drag->m_tearOutDetached)
		{
			if (wasDetached)
			{
				if (m_drag->m_tearOutPreview)
				{
					m_drag->m_tearOutPreview->hide();
				}
				if (m_drag->m_tabDragGhost)
				{
					m_drag->m_tabDragGhost->hide();
				}
			}
			else if (m_drag->m_tabDragGhost)
			{
				m_drag->m_tabDragGhost->hide();
			}
			ShellWindow* stripShell = previewZoneShellAtGlobal();
			if (!stripShell)
			{
				stripShell = m_drag->m_dragSource;
			}

			if (m_drag->m_dragSource && m_drag->m_dragTabId != 0)
			{
				if (!stripShell && nearLeave)
				{
					stripShell = m_drag->m_dragSource;
				}
				const int guestW = m_drag->m_dragTabWidth > 0
									   ? m_drag->m_dragTabWidth
									   : (m_drag->m_tabDragGhost ? m_drag->m_tabDragGhost->contentSize().width()
																 : tab_strip::kTabButtonFallbackWidth);
				if (stripShell == m_drag->m_dragSource)
				{
					for (auto& s : m_shells)
					{
						if (s && s.get() != m_drag->m_dragSource)
						{
							s->clearDropInsertIndicator();
							s->clearTabYieldPreview();
						}
					}
					// Reclaiming the source strip: drop floating chrome first so
					// yield and TearOutPreview do not coexist.
					if (m_drag->m_tearOutPreview)
					{
						m_drag->m_tearOutPreview->hide();
					}
					if (m_drag->m_tabDragGhost)
					{
						m_drag->m_tabDragGhost->hide();
					}
					m_drag->m_dragSource->previewTabYieldAtCursor(m_drag->m_dragTabId, g, 0, contentHotX);
				}
				else if (stripShell)
				{
					m_drag->m_dragSource->clearTabYieldPreview(/*keepDragTabHidden=*/true);
					stripShell->clearDropInsertIndicator();
					stripShell->previewTabYieldAtCursor(m_drag->m_dragTabId, g, guestW, contentHotX);
				}
			}
			return;
		}

		// Detached: if the cursor is over another shell's strip, pin the ghost
		// into that yield gap and drop the window preview — otherwise the dest
		// row shows an empty hole until mouse-up inserts the real tab.
		{
			// Keep the source gap and let it re-order while the cursor is still
			// over/near the source strip (tear-out without release).
			if (m_drag->m_dragSource && m_drag->m_dragTabId != 0 && !m_drag->m_dragMoveWholeShell
				&& (m_drag->m_dragSource->isOverTabDropZone(g) || m_drag->m_dragSource->isNearTabDropZone(g, 48, 32)))
			{
				m_drag->m_dragSource->setTabDragHidden(m_drag->m_dragTabId, true);
				m_drag->m_dragSource->previewTabYieldAtCursor(m_drag->m_dragTabId, g, 0, contentHotX);
			}
			ShellWindow* mergeShell = previewZoneShellAtGlobal();
			if (mergeShell && mergeShell != m_drag->m_dragSource && m_drag->m_dragTabId != 0)
			{
				if (m_drag->m_tearOutPreview)
				{
					m_drag->m_tearOutPreview->hide();
				}
				if (m_drag->m_dragSource && m_drag->m_dragTabId != 0)
				{
					// Keep the source gap; only hide the tab button.
					m_drag->m_dragSource->setTabDragHidden(m_drag->m_dragTabId, true);
				}
				for (auto& s : m_shells)
				{
					if (s && s.get() != mergeShell)
					{
						s->clearDropInsertIndicator();
						if (s.get() != m_drag->m_dragSource)
						{
							s->clearTabYieldPreview();
						}
					}
				}
				const int guestW = m_drag->m_dragTabWidth > 0
									   ? m_drag->m_dragTabWidth
									   : (m_drag->m_tabDragGhost ? m_drag->m_tabDragGhost->contentSize().width()
																 : tab_strip::kTabButtonFallbackWidth);
				mergeShell->clearDropInsertIndicator();
				mergeShell->previewTabYieldAtCursor(m_drag->m_dragTabId, g, guestW, contentHotX);
				if (m_drag->m_tabDragGhost)
				{
					m_drag->m_tabDragGhost->hide();
				}
				return;
			}
		}

		// Detached: tab ghost + window preview appear together; keep source gap.
		if (!wasDetached)
		{
			clearAllDropIndicators();
			if (m_drag->m_dragSource && m_drag->m_dragTabId != 0 && !m_drag->m_dragSource->hasTabYieldPreview())
			{
				const QRect srcTab = m_drag->m_dragSource->tabDragSlotGlobalRect(m_drag->m_dragTabId);
				if (srcTab.isValid())
				{
					m_drag->m_dragSource->previewTabYieldAtCursor(m_drag->m_dragTabId, srcTab.center(), 0, contentHotX);
				}
			}
			for (auto& s : m_shells)
			{
				if (s && s.get() != m_drag->m_dragSource)
				{
					s->clearTabYieldPreview();
				}
			}
		}
		else if (m_drag->m_dragSource && m_drag->m_dragTabId != 0)
		{
			m_drag->m_dragSource->setTabDragHidden(m_drag->m_dragTabId, true);
		}
		positionTabGhost(/*pinToStrip=*/false, nullptr, /*bumpZ=*/!wasDetached);
		if (m_drag->m_tearOutPreview && m_drag->m_tabDragGhost)
		{
			const QPoint o = m_drag->m_tabDragGhost->contentOrigin();
			const QRect tabContent(m_drag->m_tabDragGhost->pos() + o, m_drag->m_tabDragGhost->contentSize());
			const bool previewNeedShow = !m_drag->m_tearOutPreview->isVisible();
			m_drag->m_tearOutPreview->alignToTabContent(tabContent);
			if (previewNeedShow || !wasDetached)
			{
				m_drag->m_tearOutPreview->raise();
				m_drag->m_tabDragGhost->raise();
			}
		}
	}

	void ShellApp::beginOleTabDrag()
	{
		m_drag->beginOleTabDrag();
	}

	void ShellApp::endOleTabDrag()
	{
		m_drag->endOleTabDrag();
	}

	bool ShellApp::oleTabDragActive() const
	{
		return m_drag->oleTabDragActive();
	}

	void ShellApp::flushPendingDestroyList()
	{
		if (oleTabDragActive() || m_drag->m_dragActive || m_drag->m_autoMergeAnimActive)
		{
			return;
		}
		const auto pending = m_shellsPendingDestroy;
		m_shellsPendingDestroy.clear();
		for (const auto& weak : pending)
		{
			if (ShellWindow* doomed = weak.data(); doomed && shellStillAlive(doomed))
			{
				destroyShellIfEmpty(doomed);
			}
		}
	}

	void ShellApp::flushDeferredShellDestroysExcept(ShellWindow* keepAlive)
	{
		if (oleTabDragActive())
		{
			return;
		}
		QList<QPointer<ShellWindow>> kept;
		const auto pending = m_shellsPendingDestroy;
		m_shellsPendingDestroy.clear();
		QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
		for (const auto& weak : pending)
		{
			ShellWindow* doomed = weak.data();
			if (!doomed || !shellStillAlive(doomed) || doomed == keepAlive)
			{
				if (doomed && doomed == keepAlive)
				{
					kept.append(doomed);
				}
				continue;
			}
			destroyShellIfEmpty(doomed);
		}
		for (const auto& k : kept)
		{
			if (!m_shellsPendingDestroy.contains(k))
			{
				m_shellsPendingDestroy.append(k);
			}
		}
	}

	void ShellApp::destroyShellIfEmpty(ShellWindow* shell)
	{
		if (!shell)
		{
			return;
		}
		if (!tab_strip::shouldDestroyEmptyShell(shell->clientTabCount(), static_cast<int>(m_shells.size())))
		{
			if (shell->clientTabCount() == 0)
			{
				shell->setActiveTab(kHomeTabId);
			}
			return;
		}
		// A tab drag may still be running (OLE DoDragDrop pumps events through
		// processEvents, so callers can arrive here mid-drag even when they
		// look synchronous). The QDrag is parented to ShellApp, but the source
		// ShellWindow is still the drag source; destroying it mid-OLE still
		// crashes the drag loop — see m_shellsPendingDestroy. Defer and let endTabDrag flush.
		if (m_drag->m_dragActive || m_drag->m_autoMergeAnimActive || oleTabDragActive())
		{
			if (!m_shellsPendingDestroy.contains(shell))
			{
				m_shellsPendingDestroy.append(shell);
			}
			// Last client tab already moved off; do not leave a Home-only husk
			// on screen while the mouse button is still down (slow OLE release).
			shell->hide();
			return;
		}
		shell->setActiveTab(kHomeTabId);
		for (auto it = m_shells.begin(); it != m_shells.end(); ++it)
		{
			if (it->get() == shell)
			{
				ShellWindow* raw = it->release();
				m_shells.erase(it);
				raw->forceClose();
				raw->deleteLater();
				return;
			}
		}
	}

	QString ShellApp::makeTitle(ClientSession* session, int contentIndex) const
	{
		const QString appName = session ? m_sessionToAppName.value(session) : QString();
		if (m_tabTitleFactory)
		{
			const QString custom = m_tabTitleFactory(appName, contentIndex);
			if (!custom.isEmpty())
			{
				return custom;
			}
		}
		return QStringLiteral("Tab%1").arg(contentIndex);
	}
} // namespace mps::host
