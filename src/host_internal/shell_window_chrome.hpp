#ifndef __MPS_HOST_INTERNAL_SHELL_WINDOW_CHROME_H__
#define __MPS_HOST_INTERNAL_SHELL_WINDOW_CHROME_H__

// Internal (Phase 4, shell_window slice 2): frame-chrome pieces shared by the
// shell_window compilation units - the central ChromeRoot root widget and the
// Win32 DWM frame toggle. Moved verbatim from shell_window.cpp's anonymous
// namespace when the title-bar/DWM slice split off.

#include <QColor>
#include <QPainter>
#include <QPalette>
#include <QPen>
#include <QWidget>
#include <QtGlobal>

#ifdef Q_OS_WIN
#include <dwmapi.h>
#include <windows.h>
#endif

namespace mps::host
{
#ifdef Q_OS_WIN
	/// Win10 DWM paints WS_THICKFRAME in the *system* chrome color (light
	/// ~#B4B4B4, or a pale band when the app is dark). Win11-only
	/// DWMWA_BORDER_COLOR is ignored. Turn off DWM NC rendering and sync
	/// immersive dark mode; we draw the 1px stroke ourselves.
	inline void applyWin32ShellFrame(HWND hwnd, bool dark)
	{
		if (!hwnd)
		{
			return;
		}
		const DWMNCRENDERINGPOLICY ncPolicy = DWMNCRP_DISABLED;
		DwmSetWindowAttribute(hwnd, DWMWA_NCRENDERING_POLICY, &ncPolicy, sizeof(ncPolicy));
		const BOOL immersive = dark ? TRUE : FALSE;
		DwmSetWindowAttribute(hwnd, 20, &immersive, sizeof(immersive));
		DwmSetWindowAttribute(hwnd, 19, &immersive, sizeof(immersive));
		const DWORD borderNone = 0xFFFFFFFE;
		DwmSetWindowAttribute(hwnd, 34, &borderNone, sizeof(borderNone));
		const MARGINS margins{0, 0, 0, 0};
		DwmExtendFrameIntoClientArea(hwnd, &margins);
		SetWindowPos(hwnd, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
	}
#endif

	/// Central root paints the frame stroke in its own gutter. No sibling overlay:
	/// a full-window overlay is treated as opaque by Qt and covers the native
	/// SetParent embed HWND (blank client). Keep shell non-layered (no translucent).
	class ChromeRoot final : public QWidget
	{
	public:
		explicit ChromeRoot(QWidget* parent)
			: QWidget(parent)
		{
			setAttribute(Qt::WA_TranslucentBackground, false);
			setAutoFillBackground(true);
			setBackgroundRole(QPalette::Window);
		}

		void syncChrome(int newRadius, int newBorderWidth, const QColor& color)
		{
			m_radius = newRadius;
			m_borderWidth = newBorderWidth;
			m_borderColor = color;
			update();
		}

	protected:
		void paintEvent(QPaintEvent* event) override
		{
			QWidget::paintEvent(event);
			// Always paint the gutter: after activation / embed, Qt may skip
			// auto-fill on the pad band and DWM's system chrome shows through.
			QPainter painter(this);
			const bool round = m_radius > 0;
			painter.setRenderHint(QPainter::Antialiasing, round);
			painter.setPen(Qt::NoPen);
			painter.setBrush(palette().color(backgroundRole()));
			if (round)
			{
				painter.drawRoundedRect(QRectF(rect()), m_radius, m_radius);
			}
			else
			{
				painter.drawRect(rect());
			}
			if (m_borderWidth <= 0 || width() <= 0 || height() <= 0)
			{
				return;
			}
			const qreal bw = qMax(1, m_borderWidth);
			const qreal half = bw / 2.0;
			QRectF r = QRectF(rect()).adjusted(half, half, -half, -half);
			if (!r.isValid())
			{
				return;
			}
			QPen pen(m_borderColor, bw);
			pen.setJoinStyle(Qt::RoundJoin);
			pen.setCapStyle(Qt::RoundCap);
			painter.setPen(pen);
			painter.setBrush(Qt::NoBrush);
			if (round)
			{
				const qreal rad = qMax(0.0, static_cast<qreal>(m_radius) - half);
				painter.drawRoundedRect(r, rad, rad);
			}
			else
			{
				painter.drawRect(r);
			}
		}

	private:
		int m_radius = 0;
		int m_borderWidth = 0;
		QColor m_borderColor{0xd1, 0xd1, 0xd1};
	};
} // namespace mps::host

#endif // __MPS_HOST_INTERNAL_SHELL_WINDOW_CHROME_H__
