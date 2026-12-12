#include "caption_hit_win.hpp"
#include "drag_snap.hpp"
#include "embed_container.hpp"
#include "shell_app.hpp"
#include "shell_window.hpp"
#include "shell_window_chrome.hpp"
#include "shell_window_paint_util.hpp"
#include "tab_strip.hpp"

#include <QAction>
#include <QApplication>
#include <QCloseEvent>
#include <QCoreApplication>
#include <QCursor>
#include <QDrag>
#include <QEasingCurve>
#include <QEvent>
#include <QFontMetrics>
#include <QGraphicsOpacityEffect>
#include <QHash>
#include <QImage>
#include <QMenu>
#include <QMimeData>
#include <QMouseEvent>
#include <QPaintEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPalette>
#include <QPen>
#include <QPointer>
#include <QPropertyAnimation>
#include <QRegion>
#include <QResizeEvent>
#include <QShowEvent>
#include <QSizePolicy>
#include <QStackedWidget>
#include <QTimer>
#include <QVBoxLayout>
#include <QWindow>

#include <cmath>
#include <vector>

#ifdef Q_OS_WIN
#include <dwmapi.h>
#include <windows.h>
#elif !defined(Q_OS_MACOS)
#include <qpa/qplatformwindow.h>
#endif

namespace mps::host
{
	void ShellWindow::scheduleEmbedResync()
	{
		if (m_embedResyncPending)
		{
			return;
		}
		m_embedResyncPending = true;
		QTimer::singleShot(0, this,
						   [this]
						   {
							   m_embedResyncPending = false;
							   if (m_embed && m_embed->isVisible() && m_embed->has(m_activeTabId))
							   {
								   m_embed->resyncActive();
							   }
						   });
	}
	void ShellWindow::syncWorkspace()
	{
		if (!m_stack)
		{
			return;
		}
		const TabInfo* active = findTab(m_activeTabId);
		if (!active || active->isHome)
		{
			if (m_embed)
			{
				m_embed->clearActive(true);
				m_embed->hide();
			}
			if (m_faultPage)
			{
				m_faultPage->hide();
			}
			m_stack->setCurrentWidget(m_homeSlot);
			m_homeSlot->show();
			m_homeSlot->raise();
			return;
		}
		if (active->needsFaultPage())
		{
			if (m_embed)
			{
				m_embed->clearActive(true);
				m_embed->hide();
			}
			if (m_homeSlot)
			{
				m_homeSlot->hide();
			}
			updateFaultPage();
			m_stack->setCurrentWidget(m_faultPage);
			m_faultPage->show();
			m_faultPage->raise();
			return;
		}
		if (!m_embed || !m_embed->has(m_activeTabId))
		{
			m_embed->clearActive(true);
			m_embed->hide();
			if (m_faultPage)
			{
				m_faultPage->hide();
			}
			m_stack->setCurrentWidget(m_homeSlot);
			m_homeSlot->show();
			m_homeSlot->raise();
			return;
		}
		if (m_faultPage)
		{
			m_faultPage->hide();
		}
		if (m_homeSlot)
		{
			m_homeSlot->hide();
		}
		m_stack->setCurrentWidget(m_embed);
		m_embed->show();
		m_embed->activate(m_activeTabId);
		scheduleEmbedResync();
		scheduleRenderHeal();
	}
	void ShellWindow::updateFaultPage()
	{
		const TabInfo* active = findTab(m_activeTabId);
		if (!m_faultPage || !active)
		{
			return;
		}
		if (active->crashed)
		{
			m_faultTitle->setText(tr("This tab has crashed"));
			m_faultDetail->setText(tr("The client process has exited. You can close this tab or reopen the document."));
			m_faultTerminateBtn->setVisible(false);
		}
		else
		{
			m_faultTitle->setText(tr("This tab is not responding"));
			m_faultDetail->setText(tr(
				"The client has not sent a heartbeat for a while. You can terminate the process and close the tab, or try again later."));
			m_faultTerminateBtn->setVisible(active->session != nullptr);
		}
	}
	void ShellWindow::releaseEmbedTrackingForTab(qint64 tabId)
	{
		if (!m_embed)
		{
			return;
		}
		m_embed->releaseActiveIfTab(tabId);
	}

	void ShellWindow::syncEmbedToActive()
	{
		syncWorkspace();
	}
} // namespace mps::host
