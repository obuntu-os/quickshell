#include "qs_windows.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QFont>
#include <QFontDatabase>
#include <QGuiApplication>
#include <QPixmapCache>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalSocket>
#include <QQmlApplicationEngine>
#include <QQmlComponent>
#include <QQuickWindow>
#include <QScopeGuard>
#include <QSet>
#include <QTextStream>
#include <QThreadPool>
#include <QTimer>
#include <QUrl>

#ifdef _WIN32
#include <windows.h>
#include <cstdio>
#endif

static int runIpcClient(const QString& target, const QString& fn, const QStringList& args) {
	QLocalSocket sock;
	sock.connectToServer(QStringLiteral("obuntu-qs-ipc"));
	if (!sock.waitForConnected(1500)) {
		QTextStream(stderr) << "quickshell: no running IPC instance on obuntu-qs-ipc\n";
		return 1;
	}
	QJsonObject req;
	req.insert(QStringLiteral("target"), target);
	req.insert(QStringLiteral("fn"), fn);
	QJsonArray arr;
	for (const auto& a : args) arr.append(a);
	req.insert(QStringLiteral("args"), arr);
	sock.write(QJsonDocument(req).toJson(QJsonDocument::Compact) + "\n");
	sock.flush();
	if (sock.waitForReadyRead(2000)) {
		QTextStream(stdout) << sock.readAll();
	}
	return 0;
}

int main(int argc, char* argv[]) {
#ifdef _WIN32
	// Suppress Windows Error Reporting / critical-error modal dialogs so if any fault ever occurs,
	// the process exits immediately and `obuntu-win-shell.exe --supervisor` respawns it in < 500 ms.
	SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
	// Attach to parent console when invoked from CLI (--version / --check-qml / ipc) without EVER spawning a console window in GUI mode.
	// Preserve redirected stdout/stderr pipes or files (e.g. PowerShell capture or CI logs).
	const bool outRedirected = GetFileType(GetStdHandle(STD_OUTPUT_HANDLE)) != FILE_TYPE_UNKNOWN;
	const bool errRedirected = GetFileType(GetStdHandle(STD_ERROR_HANDLE)) != FILE_TYPE_UNKNOWN;
	if ((!outRedirected || !errRedirected) && AttachConsole(ATTACH_PARENT_PROCESS)) {
		FILE* f = nullptr;
		if (!outRedirected) freopen_s(&f, "CONOUT$", "w", stdout);
		if (!errRedirected) freopen_s(&f, "CONOUT$", "w", stderr);
	}
	// Native Qt6 threaded D3D11 render loop + QV4 x86-64 JIT give silky 60 FPS scrolling & instant App Center / MenuOverlay search.
	// (Override via QSG_RENDER_LOOP / QV4_FORCE_INTERPRETER env vars only if explicitly requested.)
	// Prevent Qt from accidentally picking up a mismatched `platforms\qwindows.dll` from another
	// application's global QT_PLUGIN_PATH / QT_QPA_PLATFORM_PLUGIN_PATH! Always prefer the bundled
	// plugins next to our own executable (`<exe_dir>\platforms\qwindows.dll`).
	{
		wchar_t exeBuf[MAX_PATH] = {};
		const DWORD n = GetModuleFileNameW(nullptr, exeBuf, MAX_PATH);
		if (n > 0 && n < MAX_PATH) {
			const QString exeDir = QFileInfo(QString::fromWCharArray(exeBuf, static_cast<int>(n))).absolutePath();
			const QString localPlatforms = exeDir + QStringLiteral("/platforms");
			if (QDir(localPlatforms).exists()) {
				qputenv("QT_PLUGIN_PATH", QDir::toNativeSeparators(exeDir).toUtf8());
				qputenv("QT_QPA_PLATFORM_PLUGIN_PATH", QDir::toNativeSeparators(localPlatforms).toUtf8());
			}
		}
	}
#endif
	// Fast headless CLI path (`--version` / `-V` / `ipc call ...`): use QCoreApplication (zero GUI /
	// zero qwindows.dll dependency -> 5x faster IPC and can NEVER pop up a Qt platform plugin error!).
	{
		bool isVersion = false;
		int ipcIdx = -1;
		for (int i = 1; i < argc; ++i) {
			const QString a = QString::fromLocal8Bit(argv[i]);
			if (a == QStringLiteral("--version") || a == QStringLiteral("-V")) {
				isVersion = true;
			} else if (a == QStringLiteral("ipc") && i + 3 < argc
			           && QString::fromLocal8Bit(argv[i + 1]) == QStringLiteral("call")) {
				ipcIdx = i;
				break;
			}
		}
		if (isVersion) {
			QTextStream(stdout) << "quickshell " << QUICKSHELL_WIN_VERSION
			                    << " (windows-native Qt6/QML + D3D11 RHI + Hyprland IPC)\n";
			return 0;
		}
		if (ipcIdx >= 0) {
			QCoreApplication cliApp(argc, argv);
			const QStringList cliArgs = cliApp.arguments().mid(1);
			const int ci = cliArgs.indexOf(QStringLiteral("ipc"));
			if (ci >= 0 && ci + 3 < cliArgs.size() && cliArgs[ci + 1] == QStringLiteral("call")) {
				return runIpcClient(cliArgs[ci + 2], cliArgs[ci + 3], cliArgs.mid(ci + 4));
			}
		}
	}

	qswin::configureProcessEnvironment();
	QGuiApplication app(argc, argv);
	app.setApplicationName(QStringLiteral("quickshell"));
	app.setApplicationVersion(QStringLiteral(QUICKSHELL_WIN_VERSION));

	// Load bundled Obuntu fonts (SymbolsNerdFontMono-Regular.ttf, etc.) directly into Qt's
	// font database so Nerd Font glyphs render crisply on clean PCs even before a reboot.
	// Deduplicate by filename so identical fonts across Program Files / LocalAppData are parsed once.
	{
		const QString appDir = QCoreApplication::applicationDirPath();
		const QStringList fontDirs = {
			QDir::cleanPath(appDir + QStringLiteral("/../fonts")),
			QDir::cleanPath(appDir + QStringLiteral("/fonts")),
			qEnvironmentVariable("LOCALAPPDATA") + QStringLiteral("\\Obuntu\\fonts"),
		};
		QSet<QString> loadedFonts;
		for (const QString& dirPath : fontDirs) {
			QDir fdir(dirPath);
			if (!fdir.exists()) continue;
			const QStringList files = fdir.entryList(
				{ QStringLiteral("*.ttf"), QStringLiteral("*.otf") },
				QDir::Files | QDir::Readable);
			for (const QString& fn : files) {
				const QString key = fn.toLower();
				if (loadedFonts.contains(key)) continue;
				loadedFonts.insert(key);
				QFontDatabase::addApplicationFont(fdir.absoluteFilePath(fn));
			}
		}
	}
	// Explicit Obuntu Nerd Font + UI font fallback chain so TopBar/Dock/Panel icons match Obuntu Linux 1:1
	QFont::insertSubstitutions(QStringLiteral("JetBrains Mono"), {
		QStringLiteral("JetBrainsMono Nerd Font Mono"),
		QStringLiteral("JetBrainsMono NF"),
		QStringLiteral("Symbols Nerd Font Mono"),
		QStringLiteral("Segoe UI Symbol"),
	});
	QFont::insertSubstitutions(QStringLiteral("Inter"), {
		QStringLiteral("Segoe UI"),
		QStringLiteral("Symbols Nerd Font Mono"),
		QStringLiteral("Segoe UI Symbol"),
	});
	QFont::insertSubstitutions(QStringLiteral("Segoe UI"), {
		QStringLiteral("Symbols Nerd Font Mono"),
		QStringLiteral("Segoe UI Symbol"),
	});
	QFont::insertSubstitutions(QStringLiteral("Archivo"), {
		QStringLiteral("Inter"),
		QStringLiteral("Segoe UI"),
		QStringLiteral("Symbols Nerd Font Mono"),
		QStringLiteral("Segoe UI Symbol"),
	});
	QFont::insertSubstitutions(QStringLiteral("JetBrainsMono Nerd Font"), {
		QStringLiteral("JetBrains Mono"),
		QStringLiteral("Symbols Nerd Font Mono"),
		QStringLiteral("Segoe UI Symbol"),
	});
	// Cap global worker pool to 2 threads & Qt pixmap cache to 4 MB for minimal idle RAM/threads
	QThreadPool::globalInstance()->setMaxThreadCount(2);
	QPixmapCache::setCacheLimit(4096);

	const QStringList args = app.arguments().mid(1);
	if (args.contains(QStringLiteral("--version")) || args.contains(QStringLiteral("-V"))) {
		QTextStream(stdout) << "quickshell " << QUICKSHELL_WIN_VERSION
		                    << " (windows-native Qt6/QML + D3D11 RHI + Hyprland IPC)\n";
		return 0;
	}

	QString qmlPath;
	bool checkOnly = false;
	int ipcIdx = args.indexOf(QStringLiteral("ipc"));
	if (ipcIdx >= 0 && ipcIdx + 3 < args.size() && args[ipcIdx + 1] == QStringLiteral("call")) {
		return runIpcClient(args[ipcIdx + 2], args[ipcIdx + 3], args.mid(ipcIdx + 4));
	}

	for (int i = 0; i < args.size(); ++i) {
		if ((args[i] == QStringLiteral("-p") || args[i] == QStringLiteral("--path")) && i + 1 < args.size()) {
			qmlPath = args[++i];
		} else if (args[i] == QStringLiteral("--check-qml") && i + 1 < args.size()) {
			checkOnly = true;
			qmlPath = args[++i];
		}
	}

	if (qmlPath.isEmpty()) {
		const QString siblingQml = QDir::cleanPath(QCoreApplication::applicationDirPath() + QStringLiteral("/../quickshell/shell.qml"));
		const QString pfQml = qEnvironmentVariable("ProgramFiles") + QStringLiteral("\\Obuntu\\quickshell\\shell.qml");
		const QString localQml = qEnvironmentVariable("LOCALAPPDATA") + QStringLiteral("\\Obuntu\\quickshell\\shell.qml");
		if (QFileInfo::exists(siblingQml)) qmlPath = siblingQml;
		else if (!qEnvironmentVariable("ProgramFiles").isEmpty() && QFileInfo::exists(pfQml)) qmlPath = pfQml;
		else if (QFileInfo::exists(localQml)) qmlPath = localQml;
		else {
			QTextStream(stdout) << "Usage: quickshell -p <path/to/shell.qml> | --check-qml <file.qml> | ipc call <target> <fn>\n";
			return 0;
		}
	}

	QFileInfo fi(qmlPath);
	if (!fi.exists()) {
		QTextStream(stderr) << "quickshell: QML file not found: " << qmlPath << "\n";
		return 2;
	}

	QQmlApplicationEngine engine;
	qswin::registerQmlModules(engine);

	QString rootDir = fi.absolutePath();
	QString relFile = fi.fileName();
	{
		QDir parentDir = fi.dir();
		if (parentDir.cdUp() && QFileInfo::exists(parentDir.absoluteFilePath(QStringLiteral("shell.qml")))) {
			rootDir = parentDir.absolutePath();
			relFile = parentDir.relativeFilePath(fi.absoluteFilePath());
		}
	}
	const QString mirrorImportRoot = qswin::prepareQsImportMirror(rootDir);
	auto cleanupMirror = qScopeGuard([mirrorImportRoot, rootDir]() {
		// Preserve persistent content-hashed mirrors (`qml-v2-*`) so Qt's QML disk cache
		// hits 100% of pre-compiled `.qmlc` bytecode on every subsequent boot!
		if (!mirrorImportRoot.isEmpty() && mirrorImportRoot != rootDir
		    && mirrorImportRoot.contains(QStringLiteral(".tmp-"))) {
			QDir(mirrorImportRoot).removeRecursively();
		}
	});
	engine.addImportPath(mirrorImportRoot);
	engine.addImportPath(rootDir);

	qswin::QsIpcServer ipcServer;
	if (!checkOnly) {
		ipcServer.start(QStringLiteral("obuntu-qs-ipc"));
	}

	QObject::connect(&engine, &QQmlApplicationEngine::warnings, [](const QList<QQmlError>& errs) {
		for (const auto& e : errs) {
			QTextStream(stderr) << "[qml] " << e.toString() << "\n";
		}
	});

	const QUrl targetUrl = QUrl::fromLocalFile(mirrorImportRoot + QStringLiteral("/qs/") + relFile);
	if (checkOnly) {
		QQmlComponent comp(&engine, targetUrl, QQmlComponent::PreferSynchronous);
		if (comp.isError()) {
			for (const auto& e : comp.errors()) {
				QTextStream(stderr) << "[qml-error] " << e.toString() << "\n";
			}
			return 1;
		}
		QTextStream(stdout) << "QML_CHECK_PASS: " << relFile << "\n";
		return 0;
	}

	// Only the always-running desktop shell consumes the WM's push event (see setDesktopShellMode()).
	const bool isDesktopShell = fi.fileName().compare(QStringLiteral("shell.qml"), Qt::CaseInsensitive) == 0;
	qswin::setDesktopShellMode(isDesktopShell);

	engine.load(targetUrl);
	if (engine.rootObjects().isEmpty()) {
		QTextStream(stderr) << "quickshell: failed to load " << targetUrl.toString() << "\n";
		return 1;
	}

	// Desktop shell mode (`shell.qml`): never quit the shell if a popup or FloatingWindow closes!
	if (isDesktopShell) {
		app.setQuitOnLastWindowClosed(false);
	}

	// JS garbage collection after start-up has settled (once Late.qml is in). There is no periodic GC
	// timer any more: after that the heap is collected following activity (see setActiveQmlEngine()).
	qswin::setActiveQmlEngine(&engine);
	QTimer::singleShot(2500, &engine, []() { qswin::performMemoryTrim(); });
	QTimer::singleShot(7000, &engine, []() { qswin::performMemoryTrim(); });

	return app.exec();
}
