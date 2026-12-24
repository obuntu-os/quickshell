#include "qs_windows.h"

#include <QDir>
#include <QFileInfo>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalSocket>
#include <QQmlApplicationEngine>
#include <QQmlComponent>
#include <QQuickWindow>
#include <QTextStream>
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
	// Attach to parent console when invoked from CLI (--version / --check-qml / ipc) without EVER spawning a console window in GUI mode.
	// Preserve redirected stdout/stderr pipes or files (e.g. PowerShell capture or CI logs).
	const bool outRedirected = GetFileType(GetStdHandle(STD_OUTPUT_HANDLE)) != FILE_TYPE_UNKNOWN;
	const bool errRedirected = GetFileType(GetStdHandle(STD_ERROR_HANDLE)) != FILE_TYPE_UNKNOWN;
	if ((!outRedirected || !errRedirected) && AttachConsole(ATTACH_PARENT_PROCESS)) {
		FILE* f = nullptr;
		if (!outRedirected) freopen_s(&f, "CONOUT$", "w", stdout);
		if (!errRedirected) freopen_s(&f, "CONOUT$", "w", stderr);
	}
	// Single shared D3D11/GUI render loop eliminates per-window render threads & cuts idle PrivateMem/thread count dramatically.
	if (!qEnvironmentVariableIsSet("QSG_RENDER_LOOP")) {
		qputenv("QSG_RENDER_LOOP", "basic");
	}
	// Release unused QML/V4 heap blocks aggressively & avoid executable JIT page bloat across 72 QMLs.
	if (!qEnvironmentVariableIsSet("QV4_FORCE_INTERPRETER")) {
		qputenv("QV4_FORCE_INTERPRETER", "1");
	}
	if (!qEnvironmentVariableIsSet("QV4_GC_MAX_STACK_SIZE")) {
		qputenv("QV4_GC_MAX_STACK_SIZE", "2097152");
	}
#endif
	QGuiApplication app(argc, argv);
	app.setApplicationName(QStringLiteral("quickshell"));
	app.setApplicationVersion(QStringLiteral(QUICKSHELL_WIN_VERSION));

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
		const QString def = qEnvironmentVariable("LOCALAPPDATA") + QStringLiteral("\\Obuntu\\quickshell\\shell.qml");
		if (QFileInfo::exists(def)) qmlPath = def;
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

	engine.load(targetUrl);
	if (engine.rootObjects().isEmpty()) {
		QTextStream(stderr) << "quickshell: failed to load " << targetUrl.toString() << "\n";
		return 1;
	}

	// Desktop shell mode (`shell.qml`): never quit the shell if a popup or FloatingWindow closes!
	if (fi.fileName().compare(QStringLiteral("shell.qml"), Qt::CaseInsensitive) == 0) {
		app.setQuitOnLastWindowClosed(false);
	}

	// Post-startup + post-Late.qml + periodic idle memory trim (zero visual impact, drops Private/WS sharply)
	qswin::setActiveQmlEngine(&engine);
	QTimer::singleShot(2500, &engine, []() { qswin::performMemoryTrim(); });
	QTimer::singleShot(7000, &engine, []() { qswin::performMemoryTrim(); });
	auto* idleGc = new QTimer(&engine);
	QObject::connect(idleGc, &QTimer::timeout, &engine, []() { qswin::performMemoryTrim(); });
	idleGc->start(120000);

	return app.exec();
}
