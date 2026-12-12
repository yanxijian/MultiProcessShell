// demo_client sources (parent wires demos/CMakeLists.txt):
//   main.cpp, ribbon_content_window.*, ribbon_content_view.*
#include "client_app.hpp"
#include "qfluentribbon/qte_theme_source.hpp"
#include "qfluentribbon/theme_bridge.hpp"
#include "qtheme/api.hpp"
#include "qtheme/engine.hpp"
#include "qtheme/types.hpp"
#include "ribbon_content_view.hpp"
#include "theme_scheme_map.hpp"

#include <QApplication>
#include <QColor>
#include <QCommandLineParser>
#include <QCoreApplication>
#include <QDir>
#include <QLocale>
#include <QTranslator>

#include <memory>

#ifdef Q_OS_WIN
#include <windows.h>
#endif

int main(int argc, char* argv[])
{
#ifdef Q_OS_WIN
	// Align with Qt PMV2 before QApplication; keeps Host/Client embed DPI contexts matched.
	SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
	SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
#endif
	QApplication app(argc, argv);
	QCoreApplication::setOrganizationName(QStringLiteral("yanxijian"));
	QCoreApplication::setApplicationName(QStringLiteral("mps_demo_client"));

	// Demo-only catalog (mps_demo_*.qm). Host library strings live in mps_*.qm.
	QTranslator demoTr;
	for (QString lang : QLocale::system().uiLanguages())
	{
		lang.replace(QLatin1Char('-'), QLatin1Char('_'));
		if (!lang.startsWith(QLatin1String("zh"), Qt::CaseInsensitive))
		{
			continue;
		}
		const QString qm = QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("langs/mps_demo_zh_CN.qm"));
		if (demoTr.load(qm))
		{
			app.installTranslator(&demoTr);
		}
		break;
	}

	QCommandLineParser parser;
	parser.addHelpOption();
	QCommandLineOption fromHost(QStringLiteral("from-host"));
	QCommandLineOption endpoint(QStringLiteral("endpoint"), QString(), QStringLiteral("name"));
	QCommandLineOption token(QStringLiteral("pipe-token"), QString(), QStringLiteral("token"));
	QCommandLineOption protocol(QStringLiteral("protocol"), QString(), QStringLiteral("n"), QStringLiteral("1"));
	QCommandLineOption noHeartbeat(QStringLiteral("no-heartbeat"), QStringLiteral("Disable Client Heartbeat (M6 repro)"));
	parser.addOption(fromHost);
	parser.addOption(endpoint);
	parser.addOption(token);
	parser.addOption(protocol);
	parser.addOption(noHeartbeat);
	parser.process(app);

	if (!parser.isSet(fromHost) || !parser.isSet(endpoint))
	{
		qWarning("demo_client must be started by the Host (--from-host --endpoint=...)");
		return 2;
	}

	qtheme::Engine engine;
	engine.apply(&app);
	qtheme::api::bind(&engine);
	qtheme::Engine::setDefault(&engine);
	qfluentribbon::QteThemeSource themeSource(&engine);
	qfluentribbon::ThemeBridge bridge;
	bridge.bind(&themeSource);

	mps::client::ContentViewFactory factory = [&engine, &bridge](qint64 tabId, const QString& title)
	{
		return std::make_unique<mps::demo::RibbonContentView>(tabId, title, &engine, &bridge);
	};

	mps::client::ClientApp client(parser.value(endpoint), parser.value(token), std::move(factory), !parser.isSet(noHeartbeat));
	client.setAppName(QStringLiteral("demo_client"));
	client.setRequestNewContentViewMethod(QStringLiteral("demo.request_new_window"));
	client.setAppearanceHandler(
		[&engine](mps::theme::Scheme scheme)
		{
			// Full four-value mapping; the bound adapter refreshes ribbon tokens.
			// Phase 2a: setColorScheme returns Error — surface, never swallow.
			const qtheme::Error err = engine.setColorScheme(mps::demo::toQthemeColorScheme(scheme), /*force=*/true);
			if (err != qtheme::Error::None)
			{
				qWarning("appearance: scheme switch failed with error %d", static_cast<int>(err));
			}
		});
	int connectionExitCode = 0;
	QObject::connect(&client, &mps::client::ClientApp::connectionReady, &app,
					 [&]()
					 {
						 connectionExitCode = 0;
					 });
	QObject::connect(&client, &mps::client::ClientApp::connectionFailed, &app,
					 [&](const QString&)
					 {
						 connectionExitCode = 3;
						 app.quit();
					 });
	client.connectToHost();
	app.exec();
	return connectionExitCode;
}