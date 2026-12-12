#include "ribbon_content_view.hpp"

#include "qfluentribbon/ribbon_bar.hpp"
#include "qfluentribbon/theme_bridge.hpp"
#include "qte_ribbon_theme_source.hpp"
#include "qtheme/engine.hpp"
#include "qtheme/types.hpp"

namespace mps::demo
{
	RibbonContentView::RibbonContentView(qint64 tabId, const QString& title, qtheme::Engine* engine, qfluentribbon::ThemeBridge* bridge)
		: m_engine(engine)
		, m_bridge(bridge)
		, m_window(std::make_unique<RibbonContentWindow>(tabId, title, bridge))
	{
		QObject::connect(m_window.get(), &RibbonContentWindow::requestNewContentView, m_window.get(),
						 [this]()
						 {
							 if (onRequestNewContentView)
							 {
								 onRequestNewContentView();
							 }
						 });
		QObject::connect(m_window.get(), &RibbonContentWindow::requestThemeScheme, m_window.get(),
						 [this](mps::theme::Scheme scheme)
						 {
							 if (onRequestTheme)
							 {
								 onRequestTheme(scheme);
							 }
						 });
	}

	RibbonContentView::~RibbonContentView() = default;

	QWidget* RibbonContentView::widget()
	{
		return m_window.get();
	}

	qint64 RibbonContentView::tabId() const
	{
		return m_window ? m_window->tabId() : 0;
	}

	void RibbonContentView::realizeChrome()
	{
		if (m_window)
		{
			m_window->realizeChrome();
			if (m_window->ribbonBar())
			{
				m_window->ribbonBar()->polishFromStore();
			}
		}
	}

	void RibbonContentView::syncAfterEmbed()
	{
		if (m_window)
		{
			m_window->syncAfterEmbed();
		}
	}

	void RibbonContentView::applyTheme(mps::theme::Scheme scheme)
	{
		if (!m_engine)
		{
			return;
		}
		// Full four-value mapping (identical to the appearance handler). The bound
		// QteRibbonThemeSource refreshes ribbon tokens from the engine's signals;
		// this view no longer hand-picks the 7 palette colors.
		// Phase 2a: setColorScheme returns Error — surface, never swallow.
		const qtheme::Error err = m_engine->setColorScheme(toQthemeColorScheme(scheme), /*force=*/true);
		if (err != qtheme::Error::None)
		{
			qWarning("RibbonContentView: scheme switch failed with error %d", static_cast<int>(err));
		}
		if (m_window && m_window->ribbonBar())
		{
			m_window->ribbonBar()->polishFromStore();
		}
	}
} // namespace mps::demo
