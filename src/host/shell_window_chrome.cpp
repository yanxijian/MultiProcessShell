#include "caption_hit_win.hpp"
#include "drag_snap.hpp"
#include "embed_container.hpp"
#include "shell_app.hpp"
#include "shell_window.hpp"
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

#include "shell_window_chrome.hpp"
#include "shell_window_paint_util.hpp"

namespace mps::host
{
	namespace
	{
		constexpr int kDefaultWindowRadius = 8;
		constexpr int kDefaultWindowBorderWidth = 1;
		constexpr auto kPropWindowRadius = "qtheme.window.radius";
		constexpr auto kPropWindowBorderWidth = "qtheme.window.borderWidth";
		constexpr auto kPropWindowBorder = "qtheme.window.border";

		constexpr int kRoundRgnScale = 4;
		/// 4× AA rounded rect, majority-downsampled to 1-bit scanline spans.
		/// Same silhouette math on every platform; only the apply API differs.
		[[nodiscard]] std::vector<QRect> makeSupersampledRoundRectSpans(int w, int h, int r)
		{
			std::vector<QRect> spans;
			if (w <= 0 || h <= 0)
			{
				return spans;
			}
			if (r <= 0)
			{
				spans.push_back(QRect(0, 0, w, h));
				return spans;
			}
			QImage hi(w * kRoundRgnScale, h * kRoundRgnScale, QImage::Format_ARGB32_Premultiplied);
			if (hi.isNull())
			{
				spans.push_back(QRect(0, 0, w, h));
				return spans;
			}
			hi.fill(0);
			{
				QPainter p(&hi);
				p.setRenderHint(QPainter::Antialiasing, true);
				p.setPen(Qt::NoPen);
				p.setBrush(Qt::white);
				const qreal rr = static_cast<qreal>(r * kRoundRgnScale);
				p.drawRoundedRect(QRectF(0.5, 0.5, hi.width() - 1.0, hi.height() - 1.0), rr, rr);
			}
			spans.reserve(static_cast<size_t>(h));
			const int majority = (kRoundRgnScale * kRoundRgnScale * 255) / 2;
			for (int y = 0; y < h; ++y)
			{
				int x0 = -1;
				for (int x = 0; x <= w; ++x)
				{
					bool on = false;
					if (x < w)
					{
						int sum = 0;
						for (int dy = 0; dy < kRoundRgnScale; ++dy)
						{
							const QRgb* line = reinterpret_cast<const QRgb*>(hi.constScanLine(y * kRoundRgnScale + dy));
							for (int dx = 0; dx < kRoundRgnScale; ++dx)
							{
								sum += qAlpha(line[x * kRoundRgnScale + dx]);
							}
						}
						on = sum > majority;
					}
					if (on)
					{
						if (x0 < 0)
						{
							x0 = x;
						}
					}
					else if (x0 >= 0)
					{
						spans.push_back(QRect(x0, y, x - x0, 1));
						x0 = -1;
					}
				}
			}
			if (spans.empty())
			{
				spans.push_back(QRect(0, 0, w, h));
			}
			return spans;
		}
		[[nodiscard]] QRegion makeSupersampledRoundRectRegion(int w, int h, int r)
		{
			QRegion rg;
			for (const QRect& s : makeSupersampledRoundRectSpans(w, h, r))
			{
				rg += s;
			}
			return rg;
		}
#ifdef Q_OS_WIN
		[[nodiscard]] HRGN makeSupersampledRoundRectRgn(int physW, int physH, int physR)
		{
			const std::vector<QRect> spans = makeSupersampledRoundRectSpans(physW, physH, physR);
			if (spans.empty())
			{
				return nullptr;
			}
			std::vector<uchar> buffer(sizeof(RGNDATAHEADER) + spans.size() * sizeof(RECT), 0);
			auto* rd = reinterpret_cast<RGNDATA*>(buffer.data());
			rd->rdh.dwSize = sizeof(RGNDATAHEADER);
			rd->rdh.iType = RDH_RECTANGLES;
			rd->rdh.nCount = static_cast<DWORD>(spans.size());
			rd->rdh.nRgnSize = static_cast<DWORD>(spans.size() * sizeof(RECT));
			rd->rdh.rcBound = RECT{0, 0, physW, physH};
			auto* out = reinterpret_cast<RECT*>(rd->Buffer);
			for (size_t i = 0; i < spans.size(); ++i)
			{
				const QRect& s = spans[i];
				out[i] = RECT{static_cast<LONG>(s.left()), static_cast<LONG>(s.top()), static_cast<LONG>(s.left() + s.width()),
							  static_cast<LONG>(s.top() + s.height())};
			}
			return ExtCreateRegion(nullptr, static_cast<DWORD>(buffer.size()), rd);
		}
#endif
	} // namespace

#if defined(Q_OS_MACOS)
	void applyCocoaWindowRoundClip(WId viewId, qreal radiusPoints, bool enable);
#endif

	int ShellWindow::frameRadius() const
	{
		if (isMaximized() || isFullScreen())
		{
			return 0;
		}
		const QVariant v = qApp->property(kPropWindowRadius);
		const int radius = v.isValid() ? v.toInt() : kDefaultWindowRadius;
		return radius > 0 ? radius : kDefaultWindowRadius;
	}

	int ShellWindow::frameBorderWidth() const
	{
		if (isMaximized() || isFullScreen())
		{
			return 0;
		}
		const QVariant v = qApp->property(kPropWindowBorderWidth);
		const int width = v.isValid() ? v.toInt() : kDefaultWindowBorderWidth;
		return width > 0 ? width : kDefaultWindowBorderWidth;
	}

	QColor ShellWindow::frameBorderColor() const
	{
		QColor hint;
		const QVariant v = qApp->property(kPropWindowBorder);
		if (v.canConvert<QColor>())
		{
			hint = v.value<QColor>();
		}
		if (!hint.isValid())
		{
			hint = QApplication::palette().color(QPalette::Mid);
		}
		return windowFrameStroke(QApplication::palette().color(QPalette::Window), hint);
	}

	void ShellWindow::refreshNativeFrame()
	{
#ifdef Q_OS_WIN
		QWindow* wh = windowHandle();
		if (!wh)
		{
			return;
		}
		const HWND hwnd = reinterpret_cast<HWND>(wh->winId());
		if (!hwnd)
		{
			return;
		}
		SetWindowPos(hwnd, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
#endif
	}

	void ShellWindow::scheduleRenderHeal()
	{
		if (m_renderHealPending)
		{
			return;
		}
		m_renderHealPending = true;
		QTimer::singleShot(0, this,
						   [this]
						   {
							   m_renderHealPending = false;
							   healRenderSurface();
						   });
	}

	void ShellWindow::healRenderSurface()
	{
		applyNativeWindowRegion();
		// A synchronous full repaint is essential: after a DPI/geometry
		// transient the OS-side damage tracking can report the pad band as
		// clean, so update()-driven repaints never regenerate those pixels.
		// repaint() bypasses the stale damage region and flushes the whole
		// widget rect to the window surface (see class doc for the symptom).
		if (m_root)
		{
			m_root->repaint();
		}
		repaint();
		refreshNativeFrame();
	}

	bool ShellWindow::event(QEvent* event)
	{
		if (event)
		{
			switch (event->type())
			{
			// DPR flip (spurious WM_DPICHANGED churn observed while a
			// client is embedded): Qt re-lays out, but the window surface
			// keeps transient-geometry leftovers in the pad band.
			case QEvent::DevicePixelRatioChange:
			case QEvent::WindowBlocked:
			case QEvent::WindowUnblocked:
				scheduleRenderHeal();
				break;
			// Alt-tab / switching back from another app: Win10 DWM
			// repaints WS_THICKFRAME in the system chrome color. Tab
			// switches already heal (syncWorkspace); activation must too.
			// But during a tab drag, activation bounces between source and
			// target; heal() is a synchronous full repaint + DWM rebuild and
			// reads as tab-strip jitter while the target opens its yield gap.
			case QEvent::ActivationChange:
			case QEvent::WindowActivate:
			case QEvent::WindowDeactivate:
				if (!(m_app && m_app->isTabDragActive()))
				{
					scheduleRenderHeal();
				}
				break;
			default:
				break;
			}
		}
		return QMainWindow::event(event);
	}

	void ShellWindow::updateFrameChrome()
	{
		const int bw = frameBorderWidth();
		const int radius = frameRadius();
		// Gutter ≥ radius: title/stack are square and would cover the rounded
		// stroke if inset is only 1px (broken corners). The gutter is painted
		// Window-color by ChromeRoot so it matches the title bar (not DWM gray).
		const int pad = radius > 0 ? qMax(bw, radius) : bw;
		if (m_rootLay)
		{
			m_rootLay->setContentsMargins(pad, pad, pad, pad);
		}
		applyNativeWindowRegion();
		if (auto* root = static_cast<ChromeRoot*>(m_root))
		{
			root->syncChrome(radius, bw, frameBorderColor());
		}
		scheduleCaptionHitCacheRefresh(); // band thickness / title bar frame may change
		update();
	}

	/// Rounded window clip at native pixels. 4× majority downsample is the
	/// finest staircase a 1-bit region allows (Win32 / X11). macOS uses the
	/// compositor's AA cornerRadius instead. QWidget::setMask is avoided on
	/// HiDPI: QHighDpi::toNativeLocalRegion scales each rect with rounding.
	void ShellWindow::applyNativeWindowRegion()
	{
		// Hidden shells are created off-screen during tear-out; skip the 4×
		// region raster until showEvent so the new window appears sooner.
		if (!isVisible())
		{
			return;
		}
#ifdef Q_OS_WIN
		QWindow* wh = windowHandle();
		if (!wh)
		{
			return;
		}
		const HWND hwnd = reinterpret_cast<HWND>(wh->winId());
		if (!hwnd)
		{
			return;
		}
		applyWin32ShellFrame(hwnd, QApplication::palette().color(QPalette::Window).lightness() < 128);
		const int radius = frameRadius();
		if (radius <= 0)
		{
			// Maximized / fullscreen: full rectangle, no region.
			SetWindowRgn(hwnd, nullptr, TRUE);
			return;
		}
		RECT wr{};
		GetWindowRect(hwnd, &wr);
		const int physW = static_cast<int>(wr.right - wr.left);
		const int physH = static_cast<int>(wr.bottom - wr.top);
		if (physW <= 0 || physH <= 0)
		{
			return;
		}
		const qreal dpr = devicePixelRatioF() > 0.0 ? devicePixelRatioF() : 1.0;
		const int physR = qMax(1, qRound(radius * dpr));
		if (HRGN rgn = makeSupersampledRoundRectRgn(physW, physH, physR))
		{
			if (!SetWindowRgn(hwnd, rgn, TRUE))
			{
				DeleteObject(rgn);
			}
		}
#elif defined(Q_OS_MACOS)
		QWindow* wh = windowHandle();
		if (!wh)
		{
			return;
		}
		clearMask();
		const int radius = frameRadius();
		applyCocoaWindowRoundClip(wh->winId(), static_cast<qreal>(radius), radius > 0);
#else
		QWindow* wh = windowHandle();
		if (!wh)
		{
			return;
		}
		const int radius = frameRadius();
		if (radius <= 0)
		{
			clearMask();
			if (QPlatformWindow* pw = wh->handle())
			{
				pw->setMask(QRegion());
			}
			return;
		}
		const qreal dpr = wh->devicePixelRatio() > 0.0 ? wh->devicePixelRatio() : 1.0;
		const int physW = qMax(1, qRound(static_cast<qreal>(wh->width()) * dpr));
		const int physH = qMax(1, qRound(static_cast<qreal>(wh->height()) * dpr));
		const int physR = qMax(1, qRound(static_cast<qreal>(radius) * dpr));
		const QRegion native = makeSupersampledRoundRectRegion(physW, physH, physR);
		if (QPlatformWindow* pw = wh->handle())
		{
			pw->setMask(native);
		}
		else
		{
			setMask(makeSupersampledRoundRectRegion(width(), height(), radius));
		}
#endif
	}

	void ShellWindow::scheduleCaptionHitCacheRefresh()
	{
		if (m_hitCacheRefreshScheduled)
		{
			return;
		}
		m_hitCacheRefreshScheduled = true;
		// Next tick: layout must be activated before child geometry is final.
		QTimer::singleShot(0, this,
						   [this]()
						   {
							   m_hitCacheRefreshScheduled = false;
							   refreshCaptionHitCache();
						   });
	}

	void ShellWindow::refreshCaptionHitCache()
	{
		if (!m_titleBar)
		{
			return;
		}
		// Window-local logical rects — the same space caption_hit_win.cpp
		// converts physical screen coordinates into.
		m_hitTitleBarRect = QRect(m_titleBar->mapTo(this, QPoint(0, 0)), m_titleBar->size());
		const auto windowLocalRect = [this](const QWidget* w) -> QRect
		{
			return w ? QRect(w->mapTo(this, QPoint(0, 0)), w->size()) : QRect();
		};
		m_hitMinRect = windowLocalRect(m_minBtn);
		m_hitMaxRect = windowLocalRect(m_maxBtn);
		m_hitCloseRect = windowLocalRect(m_closeBtn);
		// Tab buttons cover their close buttons (children). Hidden tabs (yield
		// drag) must not keep blocking the caption.
		m_hitInteractiveRects.clear();
		for (TabButton* btn : m_tabButtons)
		{
			if (btn && btn->isVisible())
			{
				m_hitInteractiveRects.push_back(windowLocalRect(btn));
			}
		}
		// Resize grip stays at radius (not the 1px layout stroke) so edges
		// remain hittable. Helpers already return 0 when maximized/fullscreen.
		const int bw = frameBorderWidth();
		const int radius = frameRadius();
		m_hitBandThickness = radius > 0 ? qMax(bw, radius) : bw;
	}

	bool ShellWindow::isOverWindowButtons(QPoint globalPos) const
	{
		for (auto* b : {m_minBtn, m_maxBtn, m_closeBtn})
		{
			if (!b || !b->isVisible())
			{
				continue;
			}
			const QRect r(b->mapToGlobal(QPoint(0, 0)), b->size());
			if (r.contains(globalPos))
			{
				return true;
			}
		}
		return false;
	}

	bool ShellWindow::nativeEvent(const QByteArray& eventType, void* message, qintptr* result)
	{
#ifdef Q_OS_WIN
		// Remove the non-client frame that WS_THICKFRAME (added in the ctor for
		// the system snap engine — see there) would otherwise draw: client area
		// == full window rect. Handle both Qt delivery paths and both wParam
		// values — Win10 DefWindowProc otherwise insets ~SM_CXFRAME (~8px) in
		// the system chrome color (light #B4B4B4 / a pale band on a dark app).
		if (eventType == QByteArrayLiteral("windows_generic_MSG") || eventType == QByteArrayLiteral("windows_dispatcher_MSG"))
		{
			const auto* ncMsg = static_cast<const MSG*>(message);
			if (ncMsg && ncMsg->message == WM_NCCALCSIZE)
			{
				if (result)
				{
					*result = 0;
				}
				return true;
			}
			if (ncMsg && ncMsg->message == WM_NCPAINT)
			{
				if (result)
				{
					*result = 0;
				}
				return true;
			}
			// Focus change: DefWindowProc would redraw the DWM/classic NC
			// frame (the same band that vanishes after a tab switch). lParam
			// -1 skips that paint; we still accept the active-state change.
			if (ncMsg && ncMsg->message == WM_NCACTIVATE)
			{
				applyWin32ShellFrame(ncMsg->hwnd, QApplication::palette().color(QPalette::Window).lightness() < 128);
				if (result)
				{
					*result = DefWindowProcW(ncMsg->hwnd, WM_NCACTIVATE, ncMsg->wParam, static_cast<LPARAM>(-1));
				}
				scheduleRenderHeal();
				return true;
			}
			if (ncMsg && ncMsg->message == WM_ACTIVATE)
			{
				applyWin32ShellFrame(ncMsg->hwnd, QApplication::palette().color(QPalette::Window).lightness() < 128);
				scheduleRenderHeal();
			}
			if (ncMsg && (ncMsg->message == WM_DWMCOMPOSITIONCHANGED || ncMsg->message == WM_THEMECHANGED))
			{
				scheduleRenderHeal();
			}
			// Region self-healing: Qt clears the window region on some internal
			// paths (QWindowsWindow::handleDpiChanged -> SetWindowRgn(null))
			// that never reach changeEvent. Re-apply the rounded region one
			// spin later (after Qt finished its own handling).
			if (ncMsg && ncMsg->message == WM_DPICHANGED)
			{
				QTimer::singleShot(0, this,
								   [this]()
								   {
									   updateFrameChrome();
								   });
			}
		}
		// NC hit-test / caption-button adapter first (generic messages only; NC
		// messages never arrive through windows_dispatcher_MSG).
		if (eventType == QByteArrayLiteral("windows_generic_MSG") && nativeCaptionEvent(message, result))
		{
			return true;
		}
		if (eventType == QByteArrayLiteral("windows_generic_MSG") || eventType == QByteArrayLiteral("windows_dispatcher_MSG"))
		{
			const auto* msg = static_cast<const MSG*>(message);
			const quintptr clientWindow = m_embed ? m_embed->activeClientWindow() : 0;
			if (msg && clientWindow
				&& (msg->message == WM_KEYDOWN || msg->message == WM_KEYUP || msg->message == WM_CHAR || msg->message == WM_SYSKEYDOWN
					|| msg->message == WM_SYSKEYUP || msg->message == WM_SYSCHAR))
			{
				if (msg->message != WM_KEYDOWN || msg->wParam != 'F' || (GetKeyState(VK_CONTROL) & 0x8000) == 0)
				{
					PostMessageW(reinterpret_cast<HWND>(clientWindow), msg->message, msg->wParam, msg->lParam);
					if (result)
					{
						*result = 0;
					}
					return true;
				}
			}
		}
#else
		Q_UNUSED(eventType);
		Q_UNUSED(message);
		Q_UNUSED(result);
#endif
		return QMainWindow::nativeEvent(eventType, message, result);
	}

	bool ShellWindow::eventFilter(QObject* watched, QEvent* event)
	{
		// Fallback refresh for the NC caption rect cache: any title bar relayout
		// (tabs added / removed / width change) shifts buttons and tab rects.
		if (watched == m_titleBar && event->type() == QEvent::LayoutRequest)
		{
			scheduleCaptionHitCacheRefresh();
		}
		return QMainWindow::eventFilter(watched, event);
	}
} // namespace mps::host
