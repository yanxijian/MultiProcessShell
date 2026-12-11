#ifndef __MPS_DEMO_CLIENT_QTE_RIBBON_THEME_SOURCE_H__
#define __MPS_DEMO_CLIENT_QTE_RIBBON_THEME_SOURCE_H__

#include "qfluentribbon/ribbon_theme_source.hpp"
#include "qtheme/api.hpp"
#include "qtheme/engine.hpp"
#include "qtheme/store.hpp"
#include "qtheme/types.hpp"
#include "theme_scheme.hpp"

#include <QColor>

namespace mps::demo
{
	/// Full four-value mapping shared by the appearance handler and the view's
	/// applyTheme (the two Engine writes must map identically).
	[[nodiscard]] inline qtheme::ColorScheme toQthemeColorScheme(mps::theme::Scheme scheme)
	{
		switch (scheme)
		{
		case mps::theme::Scheme::Dark:
			return qtheme::ColorScheme::Dark;
		case mps::theme::Scheme::HighContrast:
			return qtheme::ColorScheme::HighContrast;
		case mps::theme::Scheme::System:
			return qtheme::ColorScheme::System;
		case mps::theme::Scheme::Light:
		default:
			return qtheme::ColorScheme::Light;
		}
	}

	/// Demo adapter: QThemeEngine is the single source of truth; snapshots palette +
	/// ribbon.* input metrics + DPI into the bridge. Links QTE here in the Demo, not
	/// in the core qfr_ribbon library.
	class QteRibbonThemeSource : public qfluentribbon::RibbonThemeSource
	{
		Q_OBJECT
	public:
		explicit QteRibbonThemeSource(qtheme::Engine* engine, QObject* parent = nullptr)
			: qfluentribbon::RibbonThemeSource(parent)
			, m_engine(engine)
		{
			if (!m_engine)
			{
				return;
			}
			connect(m_engine, &qtheme::Engine::packChanged, this,
					[this]()
					{
						emit themeChanged();
					});
			connect(m_engine, &qtheme::Engine::accentChanged, this,
					[this]()
					{
						emit themeChanged();
					});
			connect(m_engine, &qtheme::Engine::colorSchemeChanged, this,
					[this]()
					{
						emit themeChanged();
					});
			connect(m_engine, &qtheme::Engine::dpiScaleChanged, this,
					[this]()
					{
						emit themeChanged();
					});
		}

		[[nodiscard]] qfluentribbon::RibbonThemeSnapshot snapshot() const override
		{
			qfluentribbon::RibbonThemeSnapshot snap;
			snap.dpiScale = qtheme::api::dpiScale();
			if (!m_engine || !m_engine->store())
			{
				return snap;
			}
			qtheme::ThemeStore* store = m_engine->store();
			auto pick = [store](const QString& role, const QColor& fallback) -> QColor
			{
				const qtheme::ColorValue cv = store->color(QStringLiteral("palette"), role, fallback);
				return cv.ok ? cv.value : fallback;
			};
			snap.window = pick(QStringLiteral("window"), QColor(QStringLiteral("#F3F3F3")));
			snap.surface = pick(QStringLiteral("surface"), QColor(QStringLiteral("#FFFFFF")));
			snap.stroke = pick(QStringLiteral("stroke"), QColor(QStringLiteral("#D1D1D1")));
			snap.text = pick(QStringLiteral("text"), QColor(QStringLiteral("#1A1A1A")));
			snap.accent = pick(QStringLiteral("accent"), QColor(QStringLiteral("#0078D4")));
			snap.tertiary = pick(QStringLiteral("text.tertiary"), QColor(QStringLiteral("#8D8D8D")));
			snap.accentText = pick(QStringLiteral("accent.text"), QColor(Qt::white));

			auto metric = [store](const QString& role, int fallback) -> int
			{
				return store->metric(QStringLiteral("ribbon"), role, fallback);
			};
			snap.metrics.insert(QStringLiteral("tab.height"), metric(QStringLiteral("tab.height"), 32));
			snap.metrics.insert(QStringLiteral("group.height"), metric(QStringLiteral("group.height"), 88));
			snap.metrics.insert(QStringLiteral("group.padding"), metric(QStringLiteral("group.padding"), 6));
			snap.metrics.insert(QStringLiteral("group.titleHeight"), metric(QStringLiteral("group.titleHeight"), 18));
			snap.metrics.insert(QStringLiteral("border.width"), metric(QStringLiteral("border.width"), 1));
			snap.metrics.insert(QStringLiteral("accent.underline"), metric(QStringLiteral("accent.underline"), 3));
			snap.metrics.insert(QStringLiteral("icon.large"), metric(QStringLiteral("icon.large"), 32));
			snap.metrics.insert(QStringLiteral("icon.medium"), metric(QStringLiteral("icon.medium"), 16));
			snap.metrics.insert(QStringLiteral("icon.small"), metric(QStringLiteral("icon.small"), 16));
			snap.metrics.insert(QStringLiteral("group.height.simplified"), metric(QStringLiteral("group.height.simplified"), 40));
			snap.metrics.insert(QStringLiteral("qat.height"), metric(QStringLiteral("qat.height"), 26));
			snap.metrics.insert(QStringLiteral("backstage.nav.width"), metric(QStringLiteral("backstage.nav.width"), 180));
			snap.metrics.insert(QStringLiteral("gallery.item.width"), metric(QStringLiteral("gallery.item.width"), 56));
			snap.metrics.insert(QStringLiteral("gallery.item.height"), metric(QStringLiteral("gallery.item.height"), 64));
			return snap;
		}

	private:
		qtheme::Engine* m_engine = nullptr;
	};
} // namespace mps::demo

#endif // __MPS_DEMO_CLIENT_QTE_RIBBON_THEME_SOURCE_H__
