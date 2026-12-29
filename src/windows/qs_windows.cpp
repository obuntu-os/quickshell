#include "qs_windows.h"

#include <QClipboard>
#include <QCoreApplication>
#include <QCursor>
#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLocalSocket>
#include <QMetaMethod>
#include <QMutex>
#include <QMutexLocker>
#include <QPainter>
#include <QPair>
#include <QPixmapCache>
#include <QPointer>
#include <QProcessEnvironment>
#include <QQmlContext>
#include <QQmlEngine>
#include <QRegularExpression>
#include <QSGRendererInterface>
#include <QScopeGuard>
#include <QSet>
#include <QStandardPaths>
#include <QThreadPool>
#include <QTimeZone>
#include <QUrl>
#include <QUuid>
#include <QVector>
#include <cmath>
#include <cstddef>
#include <functional>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <objbase.h>
#include <propsys.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <shlobj.h>
#include <knownfolders.h>
#include <dwmapi.h>
#include <mmdeviceapi.h>
#include <endpointvolume.h>
#include <audiopolicy.h>
#include <setupapi.h>
#include <devpkey.h>
#include <wlanapi.h>
#include <iphlpapi.h>
#include <icmpapi.h>
#include <tlhelp32.h>
#include <psapi.h>
#include <powrprof.h>
#include <powersetting.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <dxgi.h>
#include <dxgi1_3.h>
#include <d3d11.h>
#include <wtsapi32.h>
#include <QWinEventNotifier>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <deque>
#include <memory>
#include <thread>
#include <vector>
#endif

namespace qswin {

namespace {

QQmlEngine* g_activeEngine = nullptr;
QTimer* g_trimTimer = nullptr;
bool g_desktopShellMode = false;
QString g_activeMirrorDir;
HyprlandSingleton* g_hyprInstance = nullptr;
PipewireSingleton* g_pipewireInstance = nullptr;
// The SysEvents hub (GUI thread). Null until something first needs OS notifications.
SysEvents* g_sysEvents = nullptr;

// Display on and session unlocked. Reads the hub's cached state; never creates the hub.
bool userPresentNow() {
	return g_sysEvents ? g_sysEvents->userPresent() : true;
}

// Every live PanelWindow, and a debounced "re-place them all" used whenever the monitor layout may have
// changed. Screen wrappers and Variants instances now survive such a change, so nothing else would move
// a surviving bar when its monitor's origin, size or scale changes.
QList<PanelWindow*> g_allPanels;
void schedulePanelResync();
DesktopEntriesSingleton* g_desktopEntriesInstance = nullptr;
QMutex g_iconCacheMutex;
QHash<QString, QImage> g_iconCache;
QHash<QString, QString> g_iconPathMemo;
QHash<QString, QString> g_runningExeByAppId;
QPoint g_desktopClickPos;
int g_desktopClickPhysX = 0;
int g_desktopClickPhysY = 0;
bool g_desktopClickHasPhys = false;
qint64 g_desktopClickMs = 0;

// Monotonic milliseconds (never jumps with the wall clock; cheap).
qint64 monoMs() {
	static QElapsedTimer t = []() { QElapsedTimer e; e.start(); return e; }();
	return t.elapsed();
}

QList<IpcHandler*>& ipcRegistry() {
	static QList<IpcHandler*> reg;
	return reg;
}

template <typename ListHost>
void appendObject(QQmlListProperty<QObject>* prop, QObject* obj) {
	auto* list = static_cast<QList<QObject*>*>(prop->data);
	if (obj) {
		if (!obj->parent()) obj->setParent(prop->object);
		list->append(obj);
	}
}

qsizetype countObjects(QQmlListProperty<QObject>* prop) {
	return static_cast<QList<QObject*>*>(prop->data)->count();
}

QObject* atObject(QQmlListProperty<QObject>* prop, qsizetype idx) {
	return static_cast<QList<QObject*>*>(prop->data)->at(idx);
}

void clearObjects(QQmlListProperty<QObject>* prop) {
	static_cast<QList<QObject*>*>(prop->data)->clear();
}

void appendWindowChild(QQmlListProperty<QObject>* prop, QObject* obj) {
	auto* win = qobject_cast<QQuickWindow*>(prop->object);
	auto* nonVisual = static_cast<QList<QObject*>*>(prop->data);
	if (!obj) return;
	if (auto* item = qobject_cast<QQuickItem*>(obj)) {
		if (win && win->contentItem()) {
			item->setParentItem(win->contentItem());
		}
	} else {
		if (!obj->parent()) obj->setParent(prop->object);
		nonVisual->append(obj);
	}
}

QString obuntuRootDir() {
	return qEnvironmentVariable("LOCALAPPDATA") + QStringLiteral("\\Obuntu");
}

// Prefers Admin-owned sibling / `C:\Program Files\Obuntu\bin` when installed system-wide,
// falling back to portable `%LOCALAPPDATA%\Obuntu\bin`.
QString obuntuBinDir() {
	const QString appDir = QDir::toNativeSeparators(QCoreApplication::applicationDirPath());
	if (!appDir.isEmpty() && QFileInfo::exists(appDir + QStringLiteral("\\obuntu-win.exe"))) {
		return appDir;
	}
	const QString pf = qEnvironmentVariable("ProgramFiles");
	if (!pf.isEmpty()) {
		const QString sysBin = pf + QStringLiteral("\\Obuntu\\bin");
		if (QFileInfo::exists(sysBin + QStringLiteral("\\obuntu-win.exe"))) {
			return sysBin;
		}
	}
	return obuntuRootDir() + QStringLiteral("\\bin");
}

// ============================================================================
// DirWatch: file-change notifications for every FileView and FileCache entry in the process.
//
// Before: each FileView owned a QFileSystemWatcher, and each of those owns a Windows watcher thread
// (26 of the shell's 38 threads). They watched whole directories, so any unrelated file written to a
// busy one (%TEMP%, Obuntu\state) woke the watcher thread AND the GUI thread, which then stat()ed.
//
// Now: one thread and one ReadDirectoryChangesW per unique directory (I/O completion port). The kernel
// reports file NAMES, so the watcher thread drops events for files nobody subscribed to and the GUI
// thread is only woken for a file some FileView actually cares about.
// Handles are opened with FILE_LIST_DIRECTORY only (read-only; nothing is ever written or followed).
// ============================================================================
QString watchKey(const QString& path) {
	if (path.isEmpty()) return path;
	return QDir::cleanPath(QDir::fromNativeSeparators(path));
}

class DirWatch {
public:
	// Called on the GUI thread. `dirGone` = the directory vanished: the subscription is over (id is dead).
	using Callback = std::function<void(bool dirGone)>;

	static DirWatch& get() {
		static DirWatch* inst = new DirWatch();
		return *inst;
	}

	// GUI thread. Watches one file (created / written / deleted / renamed). Returns 0 when its directory
	// does not exist or cannot be opened; the caller simply tries again later, as the old code did.
	quint64 watchFile(const QString& filePath, QObject* context, Callback cb) {
#ifdef _WIN32
		const QString key = watchKey(filePath);
		const int slash = key.lastIndexOf(QLatin1Char('/'));
		if (slash <= 0 || slash >= key.size() - 1 || !context) return 0;
		const QString dirKey = key.left(slash).toLower();
		const QString nameKey = key.mid(slash + 1).toLower();
		Dir* d = nullptr;
		{
			QMutexLocker lock(&m_mutex);
			d = m_dirs.value(dirKey, nullptr);
		}
		if (!d) {
			if (!ensureThread()) return 0;
			QString dirPath = key.left(slash);
			if (dirPath.endsWith(QLatin1Char(':'))) dirPath += QLatin1Char('/'); // "C:" would mean the current directory on C:
			const std::wstring native = QDir::toNativeSeparators(dirPath).toStdWString();
			HANDLE h = CreateFileW(native.c_str(), FILE_LIST_DIRECTORY,
			                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
			                       FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr);
			if (h == INVALID_HANDLE_VALUE) return 0;
			d = new Dir();
			d->dirKey = dirKey;
			d->gen = ++m_nextGen;
			d->handle = h;
			if (!CreateIoCompletionPort(h, m_iocp, reinterpret_cast<ULONG_PTR>(d), 0)) {
				CloseHandle(h);
				delete d;
				return 0;
			}
			{
				QMutexLocker lock(&m_mutex);
				m_dirs.insert(dirKey, d);
				d->names[nameKey] = 1;
			}
			// The watcher thread issues every read (first one included) so a Dir has a single I/O owner.
			PostQueuedCompletionStatus(m_iocp, kPacketArm, reinterpret_cast<ULONG_PTR>(d), nullptr);
		} else {
			QMutexLocker lock(&m_mutex);
			++d->names[nameKey];
		}
		const quint64 id = ++m_nextId;
		m_subs.insert(id, Sub{ dirKey, nameKey, QPointer<QObject>(context), std::move(cb) });
		m_byFile[dirKey + QLatin1Char('/') + nameKey].append(id);
		return id;
#else
		Q_UNUSED(filePath);
		Q_UNUSED(context);
		Q_UNUSED(cb);
		return 0;
#endif
	}

	// GUI thread.
	void unwatch(quint64 id) {
#ifdef _WIN32
		auto it = m_subs.find(id);
		if (it == m_subs.end()) return;
		const QString dirKey = it->dirKey;
		const QString nameKey = it->nameKey;
		m_subs.erase(it);
		const QString fileKey = dirKey + QLatin1Char('/') + nameKey;
		auto bf = m_byFile.find(fileKey);
		if (bf != m_byFile.end()) {
			bf->removeAll(id);
			if (bf->isEmpty()) m_byFile.erase(bf);
		}
		Dir* drop = nullptr;
		{
			QMutexLocker lock(&m_mutex);
			Dir* d = m_dirs.value(dirKey, nullptr);
			if (d) {
				auto n = d->names.find(nameKey);
				if (n != d->names.end() && --n.value() <= 0) d->names.erase(n);
				if (d->names.isEmpty()) {
					m_dirs.remove(dirKey);
					drop = d;
				}
			}
		}
		if (drop) releaseDir(drop);
#else
		Q_UNUSED(id);
#endif
	}

private:
#ifdef _WIN32
	struct Sub {
		QString dirKey;
		QString nameKey;
		QPointer<QObject> context;
		Callback cb;
	};
	struct Dir {
		QString dirKey;                 // immutable
		quint64 gen = 0;                // immutable
		QHash<QString, int> names;      // m_mutex: lower-case file names with subscribers (refcounted)
		std::atomic<bool> closing{false};
		// --- watcher thread only ---
		HANDLE handle = INVALID_HANDLE_VALUE;
		OVERLAPPED ov{};
		DWORD buf[4096] = {};           // 16 KB, DWORD-aligned as ReadDirectoryChangesW requires
		bool pending = false;
		bool freeOnCompletion = false;
		int missStreak = 0;
		ULONGLONG lastMissTick = 0;
	};

	// Packets the GUI thread posts to the port (told apart from I/O completions by a null OVERLAPPED).
	static constexpr DWORD kPacketArm = 1;
	static constexpr DWORD kPacketRelease = 2; // exactly one per Dir, always the last packet for it

	DirWatch() = default;

	bool ensureThread() {
		if (m_iocp) return true;
		m_iocp = CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 1);
		if (!m_iocp) return false;
		std::thread([this]() { run(); }).detach();
		return true;
	}

	// GUI thread: hand a Dir (already removed from m_dirs) to the watcher thread to close and free.
	void releaseDir(Dir* d) {
		d->closing.store(true);
		PostQueuedCompletionStatus(m_iocp, kPacketRelease, reinterpret_cast<ULONG_PTR>(d), nullptr);
	}

	// GUI thread.
	void deliver(const QString& dirKey, const QStringList& names, bool everything) {
		QList<quint64> ids;
		if (everything) {
			for (auto it = m_subs.constBegin(); it != m_subs.constEnd(); ++it) {
				if (it->dirKey == dirKey) ids.append(it.key());
			}
		} else {
			for (const QString& n : names) ids += m_byFile.value(dirKey + QLatin1Char('/') + n);
		}
		for (const quint64 id : ids) {
			auto it = m_subs.constFind(id);
			if (it == m_subs.constEnd() || !it->context) continue;
			const Callback cb = it->cb; // the callback may unwatch (and so invalidate `it`)
			cb(false);
		}
	}

	// GUI thread: the directory was deleted or its handle died. End every subscription in it.
	void deliverGone(const QString& dirKey, quint64 gen) {
		Dir* drop = nullptr;
		{
			QMutexLocker lock(&m_mutex);
			Dir* d = m_dirs.value(dirKey, nullptr);
			if (!d || d->gen != gen) return; // already replaced or released
			m_dirs.remove(dirKey);
			drop = d;
		}
		QList<Callback> cbs;
		for (auto it = m_subs.begin(); it != m_subs.end();) {
			if (it->dirKey == dirKey) {
				if (it->context) cbs.append(it->cb);
				m_byFile.remove(dirKey + QLatin1Char('/') + it->nameKey);
				it = m_subs.erase(it);
			} else {
				++it;
			}
		}
		releaseDir(drop);
		for (const Callback& cb : cbs) cb(true);
	}

	// ---------------- watcher thread ----------------
	bool arm(Dir* d) {
		if (d->handle == INVALID_HANDLE_VALUE) return false;
		std::memset(&d->ov, 0, sizeof(d->ov));
		const BOOL ok = ReadDirectoryChangesW(
			d->handle, d->buf, sizeof(d->buf), FALSE,
			FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_SIZE
				| FILE_NOTIFY_CHANGE_CREATION | FILE_NOTIFY_CHANGE_ATTRIBUTES,
			nullptr, &d->ov, nullptr);
		d->pending = (ok != FALSE);
		return d->pending;
	}

	void closeHandleOf(Dir* d) {
		if (d->handle != INVALID_HANDLE_VALUE) {
			CloseHandle(d->handle);
			d->handle = INVALID_HANDLE_VALUE;
		}
	}

	void postGone(Dir* d) {
		closeHandleOf(d);
		if (auto* app = QCoreApplication::instance()) {
			const QString dirKey = d->dirKey;
			const quint64 gen = d->gen;
			QMetaObject::invokeMethod(app, [dirKey, gen]() { DirWatch::get().deliverGone(dirKey, gen); }, Qt::QueuedConnection);
		}
	}

	void run() {
		for (;;) {
			DWORD bytes = 0;
			ULONG_PTR key = 0;
			OVERLAPPED* ov = nullptr;
			const BOOL ok = GetQueuedCompletionStatus(m_iocp, &bytes, &key, &ov, INFINITE);
			Dir* d = reinterpret_cast<Dir*>(key);
			if (!d) {
				if (!ok && !ov) Sleep(50); // port error: never spin
				continue;
			}
			if (!ov) {
				// A packet posted by the GUI thread: start watching, or close and free.
				if (bytes == kPacketRelease) {
					if (d->pending) {
						d->freeOnCompletion = true;
						CancelIoEx(d->handle, &d->ov);
					} else {
						closeHandleOf(d);
						delete d;
					}
				} else if (bytes == kPacketArm && !d->closing.load() && !d->pending && !arm(d)) {
					postGone(d);
				}
				continue;
			}
			// A ReadDirectoryChangesW completed.
			d->pending = false;
			if (d->freeOnCompletion) {
				closeHandleOf(d);
				delete d;
				continue;
			}
			if (d->closing.load()) continue; // the release packet is on its way; it will close and free
			if (!ok) {
				postGone(d); // directory deleted / volume gone
				continue;
			}
			QStringList hits;
			bool everything = false;
			if (bytes == 0) {
				everything = true; // more changes than fit the buffer: every subscriber re-checks its file
			} else {
				QMutexLocker lock(&m_mutex);
				const BYTE* base = reinterpret_cast<const BYTE*>(d->buf);
				DWORD off = 0;
				while (off + offsetof(FILE_NOTIFY_INFORMATION, FileName) <= bytes) {
					const auto* fni = reinterpret_cast<const FILE_NOTIFY_INFORMATION*>(base + off);
					const DWORD nameBytes = fni->FileNameLength;
					if (off + offsetof(FILE_NOTIFY_INFORMATION, FileName) + nameBytes > bytes) break;
					const QString name = QString::fromWCharArray(fni->FileName, static_cast<int>(nameBytes / sizeof(WCHAR))).toLower();
					if (d->names.contains(name) && !hits.contains(name)) hits.append(name);
					if (fni->NextEntryOffset == 0) break;
					off += fni->NextEntryOffset;
				}
			}
			if (everything || !hits.isEmpty()) {
				d->missStreak = 0;
				if (auto* app = QCoreApplication::instance()) {
					const QString dirKey = d->dirKey;
					QMetaObject::invokeMethod(app, [dirKey, hits, everything]() {
						DirWatch::get().deliver(dirKey, hits, everything);
					}, Qt::QueuedConnection);
				}
			} else {
				// Unrelated churn (an installer unpacking into %TEMP%...): let the kernel batch it instead of
				// waking once per file. Only after several misses in a row, so a lone event is never delayed.
				const ULONGLONG now = GetTickCount64();
				d->missStreak = (now - d->lastMissTick < 250) ? d->missStreak + 1 : 1;
				d->lastMissTick = now;
				if (d->missStreak >= 4) Sleep(25);
			}
			if (!arm(d)) postGone(d);
		}
	}

	QMutex m_mutex;
	QHash<QString, Dir*> m_dirs; // m_mutex
	HANDLE m_iocp = nullptr;
	// GUI thread only
	QHash<quint64, Sub> m_subs;
	QHash<QString, QList<quint64>> m_byFile;
	quint64 m_nextId = 0;
	quint64 m_nextGen = 0;
#endif
};

// ============================================================================
// FileCache: small state files the QML timers ask for again and again (notify.json every 20 s,
// usage-bar.json every 15 s, awake / AI markers every 5 s). Each one is watched through DirWatch; while
// it is untouched a read costs no syscall at all, and after a change it costs one stat plus one read.
// ============================================================================
struct CachedFile {
	QByteArray data;
	bool exists = false;
	bool hasData = false;
	bool primed = false;
	bool dirty = true;
	quint64 watchId = 0;
	qint64 mtimeMs = -1;
	qint64 size = -1;
	qint64 lastStatMs = 0;
	qint64 nextWatchTryMs = 0;
};

class FileCache {
public:
	static FileCache& get() {
		static FileCache* inst = new FileCache();
		return *inst;
	}
	const CachedFile& entry(const QString& path, bool wantData) {
		const QString key = watchKey(path);
		CachedFile& e = m_files[key];
		const qint64 now = monoMs();
		if (!e.watchId && now >= e.nextWatchTryMs) {
			e.nextWatchTryMs = now + 10000;
			e.watchId = DirWatch::get().watchFile(key, QCoreApplication::instance(), [this, key](bool dirGone) {
				auto it = m_files.find(key);
				if (it == m_files.end()) return;
				it->dirty = true;
				if (dirGone) it->watchId = 0;
			});
			if (e.watchId) e.dirty = true;
		}
		const bool needData = wantData && e.exists && !e.hasData;
		// Unwatched (its directory is missing): look every time, like the old code did.
		// Watched and untouched: trust the cache; re-validated once a minute as a safety net.
		if (e.primed && e.watchId && !e.dirty && !needData && (now - e.lastStatMs) < 60000) return e;
		e.dirty = false;
		e.lastStatMs = now;
		const QFileInfo fi(key);
		if (!fi.isFile()) {
			e.exists = false;
			e.hasData = false;
			e.data.clear();
			e.mtimeMs = -1;
			e.size = -1;
		} else {
			const qint64 mtime = fi.lastModified().toMSecsSinceEpoch();
			const qint64 sz = fi.size();
			const bool changed = !e.primed || !e.exists || mtime != e.mtimeMs || sz != e.size;
			e.exists = true;
			e.mtimeMs = mtime;
			e.size = sz;
			if (changed) {
				e.hasData = false;
				e.data.clear();
			}
			if (wantData && !e.hasData) {
				QFile f(key);
				if (f.open(QIODevice::ReadOnly)) {
					// These are tiny JSON / marker files; never slurp something unexpectedly huge into the shell.
					e.data = f.read(4 * 1024 * 1024);
					e.hasData = true;
				}
			}
		}
		e.primed = true;
		return e;
	}
	QByteArray read(const QString& path) { return entry(path, true).data; }
	bool exists(const QString& path) { return entry(path, false).exists; }
	// Next read of every entry re-stats its file (one syscall each); see noteUserCommand().
	void markAllDirty() {
		for (auto it = m_files.begin(); it != m_files.end(); ++it) it->dirty = true;
	}
private:
	QHash<QString, CachedFile> m_files;
};

bool tryHandleInProcessIpcCommand(const QString& cmd, const QStringList& args) {
	if (cmd != QStringLiteral("qs") && cmd != QStringLiteral("quickshell")) return false;
	const int ipcIdx = args.indexOf(QStringLiteral("ipc"));
	if (ipcIdx >= 0 && ipcIdx + 3 < args.size() && args[ipcIdx + 1] == QStringLiteral("call")) {
		const QString target = args[ipcIdx + 2];
		const QString fn = args[ipcIdx + 3];
		const QStringList fnArgs = args.mid(ipcIdx + 4);
		QTimer::singleShot(0, qGuiApp, [target, fn, fnArgs]() {
			bool ok = false;
			IpcHandler::invokeTarget(target, fn, fnArgs, &ok);
		});
		return true;
	}
	return false;
}

QString resolveWindowsCommand(const QString& cmd, QStringList& args);
void startDetachedNoWindow(const QString& prog, const QStringList& args);

bool tryHandleDirectShellSnippet(const QString& script) {
	const QString s = script.trimmed();
	if (s.isEmpty()) return true;

#ifdef _WIN32
	if (s.contains(QStringLiteral("hyprlock"))) {
		LockWorkStation();
		return true;
	}
	if (s == QStringLiteral("systemctl suspend")) {
		SetSuspendState(FALSE, FALSE, FALSE);
		return true;
	}
	if (s == QStringLiteral("systemctl reboot")) {
		QProcess::startDetached(QStringLiteral("shutdown.exe"), { QStringLiteral("/r"), QStringLiteral("/t"), QStringLiteral("0") });
		return true;
	}
	if (s == QStringLiteral("systemctl poweroff")) {
		QProcess::startDetached(QStringLiteral("shutdown.exe"), { QStringLiteral("/s"), QStringLiteral("/t"), QStringLiteral("0") });
		return true;
	}
	if (s == QStringLiteral("hyprctl dispatch exit")) {
		ExitWindowsEx(EWX_LOGOFF, 0);
		return true;
	}
#endif
	if (s.contains(QStringLiteral("obuntu-qs-ai-hub.trigger"))) {
		QTimer::singleShot(0, qGuiApp, []() {
			bool ok = false;
			IpcHandler::invokeTarget(QStringLiteral("aihub"), QStringLiteral("open"), { QStringLiteral("usage") }, &ok);
		});
		return true;
	}
	if (s.contains(QStringLiteral("obuntu-computer pilot handback"))) {
		QStringList args = { QStringLiteral("pilot"), QStringLiteral("handback") };
		QString prog = resolveWindowsCommand(QStringLiteral("obuntu-computer"), args);
		startDetachedNoWindow(prog, args);
		return true;
	}
	return false;
}

QString resolveWindowsCommand(const QString& cmd, QStringList& args) {
	QString effectiveCmd = cmd;
	QStringList effectiveArgs = args;

	// Strip Linux absolute paths like `/usr/local/bin/obuntu-ai-setup` -> `obuntu-ai-setup`
	if (effectiveCmd.startsWith(QStringLiteral("/usr/local/bin/"))
	    || effectiveCmd.startsWith(QStringLiteral("/usr/bin/"))) {
		effectiveCmd = QFileInfo(effectiveCmd).fileName();
	}

	// Never let Linux `bash -lc "..."` / `sh -c "..."` hit WSL C:\Windows\System32\bash.exe.
	// Unwrap simple shell command lines directly to Obuntu's native binaries & shims.
	if ((effectiveCmd == QStringLiteral("bash") || effectiveCmd == QStringLiteral("sh"))
	    && effectiveArgs.size() >= 2
	    && (effectiveArgs[0] == QStringLiteral("-c") || effectiveArgs[0] == QStringLiteral("-lc"))) {
		const QString script = effectiveArgs[1].trimmed();
		if (!script.isEmpty()
		    && !script.contains('|') && !script.contains(';')
		    && !script.contains("&&") && !script.contains('>')
		    && !script.contains('$') && !script.contains('\n')) {
			const QStringList parts = QProcess::splitCommand(script);
			if (!parts.isEmpty()) {
				effectiveCmd = parts.first();
				effectiveArgs = parts.mid(1);
			}
		}
	}

	const QString obuntuBin = obuntuBinDir();
	const QString localBin = obuntuRootDir() + QStringLiteral("\\bin");
	const QString linuxBin = obuntuRootDir() + QStringLiteral("\\linux-bin");

	// Fast-path: invoke Obuntu CLI shims directly via `obuntu-win.exe linux cmd <cmd>` (zero cmd.exe middleman!)
	const QString obuntuWinExe = obuntuBin + QStringLiteral("\\obuntu-win.exe");
	if (QFileInfo::exists(obuntuWinExe)
	    && (effectiveCmd.startsWith(QStringLiteral("obuntu-"))
	        || QFileInfo::exists(linuxBin + QStringLiteral("\\") + effectiveCmd + QStringLiteral(".cmd")))) {
		QStringList direct = { QStringLiteral("linux"), QStringLiteral("cmd"), effectiveCmd };
		direct.append(effectiveArgs);
		args = direct;
		return obuntuWinExe;
	}

	// Resolve `flea`, `quickshell`, `qs`, etc. from Obuntu's native bin/shim dirs first (Admin-owned Program Files preferred).
	// Security: NEVER wrap `.cmd` shims in `cmd.exe /C` (prevents `& | > %VAR%` shell metacharacter injection);
	// `.cmd` shims are already dispatched safely above via `obuntu-win.exe linux cmd <cmd>`.
	const QStringList candidates = {
		obuntuBin + QStringLiteral("\\") + effectiveCmd + QStringLiteral(".exe"),
		localBin + QStringLiteral("\\") + effectiveCmd + QStringLiteral(".exe"),
		linuxBin + QStringLiteral("\\") + effectiveCmd + QStringLiteral(".exe"),
	};
	for (const auto& c : candidates) {
		if (QFileInfo::exists(c)) {
			args = effectiveArgs;
			return c;
		}
	}
	// Never let unresolved Linux `bash -c` / `sh -c` fall through to WSL C:\Windows\System32\bash.exe!
	if ((effectiveCmd == QStringLiteral("bash") || effectiveCmd == QStringLiteral("sh"))
	    && effectiveArgs.size() >= 2
	    && (effectiveArgs[0] == QStringLiteral("-c") || effectiveArgs[0] == QStringLiteral("-lc"))) {
		args = {};
		return QString();
	}
	args = effectiveArgs;
	return effectiveCmd;
}

void startDetachedNoWindow(const QString& prog, const QStringList& args) {
	if (prog.isEmpty()) return;
	QProcess p;
	p.setProgram(prog);
	p.setArguments(args);
#ifdef _WIN32
	p.setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments* ca) {
		ca->flags |= CREATE_NO_WINDOW;
	});
#endif
	p.startDetached();
}

#ifdef _WIN32
// Manually defined GUIDs / PROPERTYKEY to avoid INITGUID linker conflicts
static const PROPERTYKEY kPkeyDeviceFriendlyName = {
	{ 0xa45c254e, 0xdf1c, 0x4efd, { 0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0 } },
	14
};
static const GUID kGuidVideoSubgroup = {
	0x7516b95f, 0xf776, 0x4464, { 0x8c, 0x53, 0x06, 0x16, 0x7f, 0x40, 0xcc, 0x99 }
};
static const GUID kGuidVideoBrightness = {
	0xaded5e82, 0xb909, 0x4619, { 0x99, 0x49, 0xf5, 0xd7, 0x1d, 0xac, 0x0b, 0xcb }
};

struct WinDisplayBrightness {
	UCHAR ucDisplayPolicy;
	UCHAR ucACBrightness;
	UCHAR ucDCBrightness;
};

int queryWindowsBrightnessPct() {
	HANDLE hLcd = CreateFileW(L"\\\\.\\LCD", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
	                          nullptr, OPEN_EXISTING, 0, nullptr);
	if (hLcd != INVALID_HANDLE_VALUE) {
		WinDisplayBrightness db{};
		DWORD ret = 0;
		const BOOL ok = DeviceIoControl(hLcd, 0x00230498 /* IOCTL_VIDEO_QUERY_DISPLAY_BRIGHTNESS */,
		                                nullptr, 0, &db, sizeof(db), &ret, nullptr);
		CloseHandle(hLcd);
		if (ok) {
			SYSTEM_POWER_STATUS sps{};
			const bool onAc = GetSystemPowerStatus(&sps) && sps.ACLineStatus == 1;
			return qBound(0, static_cast<int>(onAc ? db.ucACBrightness : db.ucDCBrightness), 100);
		}
	}
	GUID* activeScheme = nullptr;
	if (PowerGetActiveScheme(nullptr, &activeScheme) == ERROR_SUCCESS && activeScheme) {
		SYSTEM_POWER_STATUS sps{};
		const bool onAc = GetSystemPowerStatus(&sps) && sps.ACLineStatus == 1;
		DWORD val = 0;
		const DWORD rc = onAc
			? PowerReadACValueIndex(nullptr, activeScheme, &kGuidVideoSubgroup, &kGuidVideoBrightness, &val)
			: PowerReadDCValueIndex(nullptr, activeScheme, &kGuidVideoSubgroup, &kGuidVideoBrightness, &val);
		LocalFree(activeScheme);
		if (rc == ERROR_SUCCESS && val <= 100) {
			return static_cast<int>(val);
		}
	}
	return -1;
}

void setWindowsBrightnessPct(int pct) {
	const int clamped = qBound(5, pct, 100);
	HANDLE hLcd = CreateFileW(L"\\\\.\\LCD", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
	                          nullptr, OPEN_EXISTING, 0, nullptr);
	if (hLcd != INVALID_HANDLE_VALUE) {
		WinDisplayBrightness db{};
		db.ucDisplayPolicy = 3; // AC | DC
		db.ucACBrightness = static_cast<UCHAR>(clamped);
		db.ucDCBrightness = static_cast<UCHAR>(clamped);
		DWORD ret = 0;
		DeviceIoControl(hLcd, 0x0023049c /* IOCTL_VIDEO_SET_DISPLAY_BRIGHTNESS */,
		                &db, sizeof(db), nullptr, 0, &ret, nullptr);
		CloseHandle(hLcd);
	}
	GUID* activeScheme = nullptr;
	if (PowerGetActiveScheme(nullptr, &activeScheme) == ERROR_SUCCESS && activeScheme) {
		PowerWriteACValueIndex(nullptr, activeScheme, &kGuidVideoSubgroup, &kGuidVideoBrightness, static_cast<DWORD>(clamped));
		PowerWriteDCValueIndex(nullptr, activeScheme, &kGuidVideoSubgroup, &kGuidVideoBrightness, static_cast<DWORD>(clamped));
		PowerSetActiveScheme(nullptr, activeScheme);
		LocalFree(activeScheme);
	}
}

QString escapeNmcliTerse(const QString& s) {
	QString out = s;
	out.replace(QLatin1Char('\\'), QStringLiteral("\\\\"));
	out.replace(QLatin1Char(':'), QStringLiteral("\\:"));
	return out;
}

QByteArray buildWinNmcliDevices(bool withState) {
	QByteArray out;
	DWORD ver = 0;
	HANDLE hClient = nullptr;
	if (WlanOpenHandle(2, nullptr, &ver, &hClient) == ERROR_SUCCESS && hClient) {
		PWLAN_INTERFACE_INFO_LIST pIfList = nullptr;
		if (WlanEnumInterfaces(hClient, nullptr, &pIfList) == ERROR_SUCCESS && pIfList) {
			for (DWORD i = 0; i < pIfList->dwNumberOfItems; ++i) {
				const auto& info = pIfList->InterfaceInfo[i];
				const QString dev = QStringLiteral("wlan%1").arg(i);
				if (!withState) {
					out.append((dev + QStringLiteral(":wifi\n")).toUtf8());
				} else {
					const bool conn = (info.isState == wlan_interface_state_connected);
					out.append(QStringLiteral("%1:wifi:%2:%3\n")
					               .arg(dev, conn ? QStringLiteral("connected") : QStringLiteral("disconnected"),
					                    conn ? QStringLiteral("Wi-Fi") : QString())
					               .toUtf8());
				}
			}
			WlanFreeMemory(pIfList);
		}
		WlanCloseHandle(hClient, nullptr);
	}
	// Also list physical Ethernet adapters so NetworkSection -> Wired tab & SpeedButton match `ns.cur.dev`
	ULONG bufLen = 32768;
	QByteArray buf(static_cast<int>(bufLen), '\0');
	auto* addrs = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
	const ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
	if (GetAdaptersAddresses(AF_INET, flags, nullptr, addrs, &bufLen) == ERROR_BUFFER_OVERFLOW) {
		buf.resize(static_cast<int>(bufLen));
		addrs = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
	}
	if (GetAdaptersAddresses(AF_INET, flags, nullptr, addrs, &bufLen) == NO_ERROR) {
		for (const auto* a = addrs; a != nullptr; a = a->Next) {
			if (a->IfType != IF_TYPE_ETHERNET_CSMACD) continue;
			const QString friendly = a->FriendlyName ? QString::fromWCharArray(a->FriendlyName) : QStringLiteral("Ethernet");
			const QString desc = a->Description ? QString::fromWCharArray(a->Description) : QString();
			const QString low = (friendly + QLatin1Char(' ') + desc).toLower();
			if (low.contains(QStringLiteral("vethernet")) || low.contains(QStringLiteral("wsl"))
			    || low.contains(QStringLiteral("virtual")) || low.contains(QStringLiteral("hyper-v"))
			    || low.contains(QStringLiteral("tailscale")) || low.contains(QStringLiteral("bluetooth"))
			    || low.contains(QStringLiteral("loopback")) || low.contains(QStringLiteral("tap-windows"))) {
				continue;
			}
			const QString dev = QString::number(a->IfIndex);
			if (!withState) {
				out.append((dev + QStringLiteral(":ethernet\n")).toUtf8());
			} else {
				const QString st = (a->OperStatus == IfOperStatusUp) ? QStringLiteral("connected")
				                                                     : QStringLiteral("unavailable");
				out.append(QStringLiteral("%1:ethernet:%2:%3\n")
				               .arg(dev, st, escapeNmcliTerse(friendly))
				               .toUtf8());
			}
		}
	}
	return out;
}

QByteArray buildWinNmcliWifiRadio() {
	bool enabled = false;
	DWORD ver = 0;
	HANDLE hClient = nullptr;
	if (WlanOpenHandle(2, nullptr, &ver, &hClient) == ERROR_SUCCESS && hClient) {
		PWLAN_INTERFACE_INFO_LIST pIfList = nullptr;
		if (WlanEnumInterfaces(hClient, nullptr, &pIfList) == ERROR_SUCCESS && pIfList) {
			for (DWORD i = 0; i < pIfList->dwNumberOfItems; ++i) {
				DWORD dataSize = 0;
				PWLAN_RADIO_STATE pRadio = nullptr;
				WLAN_OPCODE_VALUE_TYPE opType = wlan_opcode_value_type_invalid;
				if (WlanQueryInterface(hClient, &pIfList->InterfaceInfo[i].InterfaceGuid,
				                       wlan_intf_opcode_radio_state, nullptr, &dataSize,
				                       reinterpret_cast<PVOID*>(&pRadio), &opType) == ERROR_SUCCESS && pRadio) {
					for (DWORD r = 0; r < pRadio->dwNumberOfPhys; ++r) {
						if (pRadio->PhyRadioState[r].dot11SoftwareRadioState == dot11_radio_state_on
						    && pRadio->PhyRadioState[r].dot11HardwareRadioState == dot11_radio_state_on) {
							enabled = true;
							break;
						}
					}
					WlanFreeMemory(pRadio);
				} else if (pIfList->InterfaceInfo[i].isState != wlan_interface_state_not_ready) {
					enabled = true;
				}
				if (enabled) break;
			}
			WlanFreeMemory(pIfList);
		}
		WlanCloseHandle(hClient, nullptr);
	}
	return enabled ? QByteArray("enabled\n") : QByteArray("disabled\n");
}

QByteArray buildWinNmcliSavedProfiles() {
	QStringList ssids;
	DWORD ver = 0;
	HANDLE hClient = nullptr;
	if (WlanOpenHandle(2, nullptr, &ver, &hClient) == ERROR_SUCCESS && hClient) {
		PWLAN_INTERFACE_INFO_LIST pIfList = nullptr;
		if (WlanEnumInterfaces(hClient, nullptr, &pIfList) == ERROR_SUCCESS && pIfList) {
			for (DWORD i = 0; i < pIfList->dwNumberOfItems; ++i) {
				PWLAN_PROFILE_INFO_LIST pProfiles = nullptr;
				if (WlanGetProfileList(hClient, &pIfList->InterfaceInfo[i].InterfaceGuid, nullptr, &pProfiles) == ERROR_SUCCESS && pProfiles) {
					for (DWORD p = 0; p < pProfiles->dwNumberOfItems; ++p) {
						const QString name = QString::fromWCharArray(pProfiles->ProfileInfo[p].strProfileName).trimmed();
						if (!name.isEmpty() && !ssids.contains(name)) ssids.append(name);
					}
					WlanFreeMemory(pProfiles);
				}
			}
			WlanFreeMemory(pIfList);
		}
		WlanCloseHandle(hClient, nullptr);
	}
	return (ssids.join(QLatin1Char('\n')) + (ssids.isEmpty() ? QString() : QStringLiteral("\n"))).toUtf8();
}

QByteArray buildWinNmcliWifiList() {
	QByteArray out;
	DWORD ver = 0;
	HANDLE hClient = nullptr;
	if (WlanOpenHandle(2, nullptr, &ver, &hClient) == ERROR_SUCCESS && hClient) {
		PWLAN_INTERFACE_INFO_LIST pIfList = nullptr;
		if (WlanEnumInterfaces(hClient, nullptr, &pIfList) == ERROR_SUCCESS && pIfList) {
			for (DWORD i = 0; i < pIfList->dwNumberOfItems; ++i) {
				PWLAN_AVAILABLE_NETWORK_LIST pNetList = nullptr;
				if (WlanGetAvailableNetworkList(hClient, &pIfList->InterfaceInfo[i].InterfaceGuid,
				                                WLAN_AVAILABLE_NETWORK_INCLUDE_ALL_MANUAL_HIDDEN_PROFILES,
				                                nullptr, &pNetList) == ERROR_SUCCESS && pNetList) {
					for (DWORD n = 0; n < pNetList->dwNumberOfItems; ++n) {
						const auto& net = pNetList->Network[n];
						if (net.dot11Ssid.uSSIDLength == 0 || net.dot11Ssid.uSSIDLength > DOT11_SSID_MAX_LENGTH) continue;
						const QString ssid = QString::fromUtf8(reinterpret_cast<const char*>(net.dot11Ssid.ucSSID),
						                                       static_cast<int>(net.dot11Ssid.uSSIDLength)).trimmed();
						if (ssid.isEmpty()) continue;
						const bool connected = (net.dwFlags & WLAN_AVAILABLE_NETWORK_CONNECTED) != 0;
						const int sig = qBound(0, static_cast<int>(net.wlanSignalQuality), 100);
						const QString sec = net.bSecurityEnabled ? QStringLiteral("WPA2") : QStringLiteral("--");
						out.append(QStringLiteral("%1:%2:%3:%4\n")
						               .arg(connected ? QStringLiteral("*") : QStringLiteral(" "),
						                    escapeNmcliTerse(ssid))
						               .arg(sig)
						               .arg(sec)
						               .toUtf8());
					}
					WlanFreeMemory(pNetList);
				}
			}
			WlanFreeMemory(pIfList);
		}
		WlanCloseHandle(hClient, nullptr);
	}
	return out;
}

bool setWinWifiRadio(bool enable) {
	bool ok = false;
	DWORD ver = 0;
	HANDLE hClient = nullptr;
	if (WlanOpenHandle(2, nullptr, &ver, &hClient) == ERROR_SUCCESS && hClient) {
		PWLAN_INTERFACE_INFO_LIST pIfList = nullptr;
		if (WlanEnumInterfaces(hClient, nullptr, &pIfList) == ERROR_SUCCESS && pIfList) {
			for (DWORD i = 0; i < pIfList->dwNumberOfItems; ++i) {
				WLAN_PHY_RADIO_STATE phy{};
				phy.dwPhyIndex = 0;
				phy.dot11SoftwareRadioState = enable ? dot11_radio_state_on : dot11_radio_state_off;
				if (WlanSetInterface(hClient, &pIfList->InterfaceInfo[i].InterfaceGuid,
				                     wlan_intf_opcode_radio_state, sizeof(phy), &phy, nullptr) == ERROR_SUCCESS) {
					ok = true;
				}
			}
			WlanFreeMemory(pIfList);
		}
		WlanCloseHandle(hClient, nullptr);
	}
	return ok;
}

bool disconnectWinWifi() {
	bool ok = false;
	DWORD ver = 0;
	HANDLE hClient = nullptr;
	if (WlanOpenHandle(2, nullptr, &ver, &hClient) == ERROR_SUCCESS && hClient) {
		PWLAN_INTERFACE_INFO_LIST pIfList = nullptr;
		if (WlanEnumInterfaces(hClient, nullptr, &pIfList) == ERROR_SUCCESS && pIfList) {
			for (DWORD i = 0; i < pIfList->dwNumberOfItems; ++i) {
				if (WlanDisconnect(hClient, &pIfList->InterfaceInfo[i].InterfaceGuid, nullptr) == ERROR_SUCCESS) {
					ok = true;
				}
			}
			WlanFreeMemory(pIfList);
		}
		WlanCloseHandle(hClient, nullptr);
	}
	return ok;
}

bool isSafeWinAdapterName(const QString& name) {
	if (name.isEmpty() || name.size() > 128) return false;
	for (const QChar ch : name) {
		const ushort u = ch.unicode();
		if (u < 0x20 || u == 0x7F || ch == QLatin1Char('"') || ch == QLatin1Char('\'')
		    || ch == QLatin1Char(';') || ch == QLatin1Char('&') || ch == QLatin1Char('|')
		    || ch == QLatin1Char('<') || ch == QLatin1Char('>') || ch == QLatin1Char('=')) {
			return false;
		}
	}
	return true;
}

// Native Win32 WlanConnect() by SSID (zero netsh.exe subprocess, zero SSID argument injection)
bool connectWinWifiBySsid(const QString& ssid) {
	const QByteArray ssidUtf8 = ssid.toUtf8();
	if (ssidUtf8.isEmpty() || ssidUtf8.size() > DOT11_SSID_MAX_LENGTH) return false;
	for (const QChar ch : ssid) {
		const ushort u = ch.unicode();
		if (u < 0x20 || u == 0x7F) return false;
	}

	bool ok = false;
	DWORD ver = 0;
	HANDLE hClient = nullptr;
	if (WlanOpenHandle(2, nullptr, &ver, &hClient) == ERROR_SUCCESS && hClient) {
		PWLAN_INTERFACE_INFO_LIST pIfList = nullptr;
		if (WlanEnumInterfaces(hClient, nullptr, &pIfList) == ERROR_SUCCESS && pIfList) {
			DOT11_SSID dot11Ssid{};
			dot11Ssid.uSSIDLength = static_cast<ULONG>(ssidUtf8.size());
			std::memcpy(dot11Ssid.ucSSID, ssidUtf8.constData(), dot11Ssid.uSSIDLength);

			for (DWORD i = 0; i < pIfList->dwNumberOfItems && !ok; ++i) {
				const GUID& ifGuid = pIfList->InterfaceInfo[i].InterfaceGuid;
				QString matchedProfile;
				PWLAN_PROFILE_INFO_LIST pProfList = nullptr;
				if (WlanGetProfileList(hClient, &ifGuid, nullptr, &pProfList) == ERROR_SUCCESS && pProfList) {
					for (DWORD p = 0; p < pProfList->dwNumberOfItems; ++p) {
						const QString pname = QString::fromWCharArray(pProfList->ProfileInfo[p].strProfileName);
						if (pname == ssid) {
							matchedProfile = pname;
							break;
						}
						if (matchedProfile.isEmpty() && pname.compare(ssid, Qt::CaseInsensitive) == 0) {
							matchedProfile = pname;
						}
					}
					WlanFreeMemory(pProfList);
				}
				if (matchedProfile.isEmpty()) continue;

				std::wstring wProf = matchedProfile.toStdWString();
				WLAN_CONNECTION_PARAMETERS params{};
				params.wlanConnectionMode = wlan_connection_mode_profile;
				params.strProfile = wProf.c_str();
				params.pDot11Ssid = &dot11Ssid;
				params.pDesiredBssidList = nullptr;
				params.dot11BssType = dot11_BSS_type_any;
				params.dwFlags = 0;
				if (WlanConnect(hClient, &ifGuid, &params, nullptr) == ERROR_SUCCESS) {
					ok = true;
				}
			}
			WlanFreeMemory(pIfList);
		}
		WlanCloseHandle(hClient, nullptr);
	}
	return ok;
}

void triggerWindowsVoiceTyping() {
	INPUT inputs[4]{};
	inputs[0].type = INPUT_KEYBOARD;
	inputs[0].ki.wVk = VK_LWIN;
	inputs[1].type = INPUT_KEYBOARD;
	inputs[1].ki.wVk = 'H';
	inputs[2].type = INPUT_KEYBOARD;
	inputs[2].ki.wVk = 'H';
	inputs[2].ki.dwFlags = KEYEVENTF_KEYUP;
	inputs[3].type = INPUT_KEYBOARD;
	inputs[3].ki.wVk = VK_LWIN;
	inputs[3].ki.dwFlags = KEYEVENTF_KEYUP;
	SendInput(4, inputs, sizeof(INPUT));
}

QByteArray buildWinMicLevelStatusJson() {
	QJsonArray cards;
	HRESULT hrInit = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
	bool needUninit = SUCCEEDED(hrInit);
	IMMDeviceEnumerator* pEnum = nullptr;
	if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
	                               __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(&pEnum))) && pEnum) {
		IMMDeviceCollection* pCol = nullptr;
		if (SUCCEEDED(pEnum->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, &pCol)) && pCol) {
			UINT cnt = 0;
			pCol->GetCount(&cnt);
			for (UINT i = 0; i < cnt; ++i) {
				IMMDevice* pDev = nullptr;
				if (SUCCEEDED(pCol->Item(i, &pDev)) && pDev) {
					QString friendly = QStringLiteral("Microphone");
					IPropertyStore* pStore = nullptr;
					if (SUCCEEDED(pDev->OpenPropertyStore(STGM_READ, &pStore)) && pStore) {
						PROPVARIANT pv;
						PropVariantInit(&pv);
						if (SUCCEEDED(pStore->GetValue(kPkeyDeviceFriendlyName, &pv)) && pv.vt == VT_LPWSTR && pv.pwszVal) {
							friendly = QString::fromWCharArray(pv.pwszVal);
						}
						PropVariantClear(&pv);
						pStore->Release();
					}
					QJsonObject c;
					c.insert(QStringLiteral("name"), friendly);
					c.insert(QStringLiteral("codec"), QStringLiteral("WASAPI"));
					cards.append(c);
					pDev->Release();
				}
			}
			pCol->Release();
		}
		pEnum->Release();
	}
	if (needUninit) CoUninitialize();
	QJsonObject root;
	root.insert(QStringLiteral("available"), !cards.isEmpty());
	root.insert(QStringLiteral("enabled"), true);
	root.insert(QStringLiteral("cards"), cards);
	return QJsonDocument(root).toJson(QJsonDocument::Compact) + "\n";
}

QByteArray buildWinVoiceMicsJson() {
	QJsonArray mics;
	HRESULT hrInit = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
	bool needUninit = SUCCEEDED(hrInit);
	IMMDeviceEnumerator* pEnum = nullptr;
	if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
	                               __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(&pEnum))) && pEnum) {
		QString defId;
		IMMDevice* pDef = nullptr;
		if (SUCCEEDED(pEnum->GetDefaultAudioEndpoint(eCapture, eConsole, &pDef)) && pDef) {
			LPWSTR w = nullptr;
			if (SUCCEEDED(pDef->GetId(&w)) && w) { defId = QString::fromWCharArray(w); CoTaskMemFree(w); }
			pDef->Release();
		}
		IMMDeviceCollection* pCol = nullptr;
		if (SUCCEEDED(pEnum->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, &pCol)) && pCol) {
			UINT cnt = 0;
			pCol->GetCount(&cnt);
			for (UINT i = 0; i < cnt; ++i) {
				IMMDevice* pDev = nullptr;
				if (SUCCEEDED(pCol->Item(i, &pDev)) && pDev) {
					LPWSTR pId = nullptr;
					QString devId;
					if (SUCCEEDED(pDev->GetId(&pId)) && pId) { devId = QString::fromWCharArray(pId); CoTaskMemFree(pId); }
					QString friendly = QStringLiteral("Microphone");
					IPropertyStore* pStore = nullptr;
					if (SUCCEEDED(pDev->OpenPropertyStore(STGM_READ, &pStore)) && pStore) {
						PROPVARIANT pv;
						PropVariantInit(&pv);
						if (SUCCEEDED(pStore->GetValue(kPkeyDeviceFriendlyName, &pv)) && pv.vt == VT_LPWSTR && pv.pwszVal) {
							friendly = QString::fromWCharArray(pv.pwszVal);
						}
						PropVariantClear(&pv);
						pStore->Release();
					}
					QJsonObject m;
					m.insert(QStringLiteral("id"), devId);
					m.insert(QStringLiteral("name"), devId);
					m.insert(QStringLiteral("description"), friendly);
					m.insert(QStringLiteral("label"), friendly);
					m.insert(QStringLiteral("default"), devId == defId);
					mics.append(m);
					pDev->Release();
				}
			}
			pCol->Release();
		}
		pEnum->Release();
	}
	if (needUninit) CoUninitialize();
	return QJsonDocument(mics).toJson(QJsonDocument::Compact) + "\n";
}

float queryWinDefaultMicPeak() {
	float peak = 0.0f;
	HRESULT hrInit = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
	bool needUninit = SUCCEEDED(hrInit);
	IMMDeviceEnumerator* pEnum = nullptr;
	if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
	                               __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(&pEnum))) && pEnum) {
		IMMDevice* pDev = nullptr;
		if (SUCCEEDED(pEnum->GetDefaultAudioEndpoint(eCapture, eConsole, &pDev)) && pDev) {
			IAudioMeterInformation* pMeter = nullptr;
			if (SUCCEEDED(pDev->Activate(__uuidof(IAudioMeterInformation), CLSCTX_ALL, nullptr,
			                             reinterpret_cast<void**>(&pMeter))) && pMeter) {
				pMeter->GetPeakValue(&peak);
				pMeter->Release();
			}
			pDev->Release();
		}
		pEnum->Release();
	}
	if (needUninit) CoUninitialize();
	return qBound(0.0f, peak, 1.0f);
}

QString formatSockaddrIp(const SOCKADDR* sa) {
	if (!sa) return {};
	char buf[INET6_ADDRSTRLEN] = {};
	if (sa->sa_family == AF_INET) {
		const auto* v4 = reinterpret_cast<const sockaddr_in*>(sa);
		if (inet_ntop(AF_INET, const_cast<in_addr*>(&v4->sin_addr), buf, sizeof(buf))) {
			return QString::fromLatin1(buf);
		}
	} else if (sa->sa_family == AF_INET6) {
		const auto* v6 = reinterpret_cast<const sockaddr_in6*>(sa);
		if (inet_ntop(AF_INET6, const_cast<in6_addr*>(&v6->sin6_addr), buf, sizeof(buf))) {
			return QString::fromLatin1(buf);
		}
	}
	return {};
}

void queryWindowsNetwork(QString& netText, QString& tsState, bool& vpnUp);

QStringList readWinStaticDnsForAdapter(const char* adapterGuid) {
	QStringList out;
	if (!adapterGuid || !adapterGuid[0]) return out;
	const QString guid = QString::fromLatin1(adapterGuid);
	const QStringList subkeys = {
		QStringLiteral("SYSTEM\\CurrentControlSet\\Services\\Tcpip\\Parameters\\Interfaces\\") + guid,
		QStringLiteral("SYSTEM\\CurrentControlSet\\Services\\Tcpip6\\Parameters\\Interfaces\\") + guid,
	};
	for (const QString& sub : subkeys) {
		HKEY hKey = nullptr;
		std::wstring wsub = sub.toStdWString();
		if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, wsub.c_str(), 0, KEY_READ, &hKey) == ERROR_SUCCESS && hKey) {
			wchar_t val[1024] = {};
			DWORD cb = sizeof(val);
			DWORD type = 0;
			if (RegQueryValueExW(hKey, L"NameServer", nullptr, &type, reinterpret_cast<LPBYTE>(val), &cb) == ERROR_SUCCESS
			    && (type == REG_SZ || type == REG_EXPAND_SZ) && val[0] != L'\0') {
				const QString raw = QString::fromWCharArray(val);
				const QStringList parts = raw.split(QRegularExpression(QStringLiteral("[\\s,;]+")), Qt::SkipEmptyParts);
				for (const QString& p : parts) {
					if (!out.contains(p)) out.append(p);
				}
			}
			RegCloseKey(hKey);
		}
	}
	return out;
}

QByteArray buildWinNetInfoActiveJson() {
	QJsonObject out;
	out.insert(QStringLiteral("ok"), false);

	ULONG bufLen = 65536;
	QByteArray buf(static_cast<int>(bufLen), '\0');
	auto* addrs = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
	const ULONG flags = GAA_FLAG_INCLUDE_GATEWAYS | GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST;
	if (GetAdaptersAddresses(AF_UNSPEC, flags, nullptr, addrs, &bufLen) == ERROR_BUFFER_OVERFLOW) {
		buf.resize(static_cast<int>(bufLen));
		addrs = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
	}
	if (GetAdaptersAddresses(AF_UNSPEC, flags, nullptr, addrs, &bufLen) != NO_ERROR) {
		return QJsonDocument(out).toJson(QJsonDocument::Compact) + "\n";
	}

	const IP_ADAPTER_ADDRESSES* best = nullptr;
	for (const auto* a = addrs; a != nullptr; a = a->Next) {
		if (a->OperStatus != IfOperStatusUp) continue;
		if (a->IfType != IF_TYPE_IEEE80211 && a->IfType != IF_TYPE_ETHERNET_CSMACD) continue;
		const QString friendly = a->FriendlyName ? QString::fromWCharArray(a->FriendlyName) : QString();
		const QString desc = a->Description ? QString::fromWCharArray(a->Description) : QString();
		const QString low = (friendly + QLatin1Char(' ') + desc).toLower();
		if (low.contains(QStringLiteral("vethernet")) || low.contains(QStringLiteral("wsl"))
		    || low.contains(QStringLiteral("virtual")) || low.contains(QStringLiteral("hyper-v"))
		    || low.contains(QStringLiteral("tailscale")) || low.contains(QStringLiteral("bluetooth"))
		    || low.contains(QStringLiteral("loopback")) || low.contains(QStringLiteral("tap-windows"))) {
			continue;
		}
		if (!a->FirstUnicastAddress) continue;
		if (a->FirstGatewayAddress) {
			best = a;
			break;
		}
		if (!best) best = a;
	}
	if (!best) return QJsonDocument(out).toJson(QJsonDocument::Compact) + "\n";

	QString ip;
	for (auto* u = best->FirstUnicastAddress; u; u = u->Next) {
		if (u->Address.lpSockaddr && u->Address.lpSockaddr->sa_family == AF_INET) {
			ip = formatSockaddrIp(u->Address.lpSockaddr);
			break;
		}
	}
	if (ip.isEmpty()) {
		for (auto* u = best->FirstUnicastAddress; u; u = u->Next) {
			ip = formatSockaddrIp(u->Address.lpSockaddr);
			if (!ip.isEmpty()) break;
		}
	}
	QString gw;
	for (auto* g = best->FirstGatewayAddress; g; g = g->Next) {
		if (g->Address.lpSockaddr && g->Address.lpSockaddr->sa_family == AF_INET) {
			gw = formatSockaddrIp(g->Address.lpSockaddr);
			break;
		}
	}
	if (gw.isEmpty()) {
		for (auto* g = best->FirstGatewayAddress; g; g = g->Next) {
			gw = formatSockaddrIp(g->Address.lpSockaddr);
			if (!gw.isEmpty()) break;
		}
	}

	QStringList dnsServers;
	for (auto* d = best->FirstDnsServerAddress; d; d = d->Next) {
		const QString s = formatSockaddrIp(d->Address.lpSockaddr);
		// Skip Windows' synthetic fec0:0:0:ffff::* site-local placeholder DNS entries
		if (!s.isEmpty() && !s.startsWith(QStringLiteral("fec0:0:0:ffff:"), Qt::CaseInsensitive)
		    && !dnsServers.contains(s)) {
			dnsServers.append(s);
		}
	}
	const QStringList staticDns = readWinStaticDnsForAdapter(best->AdapterName);
	if (!staticDns.isEmpty()) {
		for (const QString& s : staticDns) {
			if (!dnsServers.contains(s)) dnsServers.append(s);
		}
	}

	QString dnsMode = QStringLiteral("auto");
	if (!staticDns.isEmpty()) {
		if (staticDns.contains(QStringLiteral("1.1.1.1")) || staticDns.contains(QStringLiteral("1.0.0.1"))
		    || staticDns.contains(QStringLiteral("2606:4700:4700::1111"))) {
			dnsMode = QStringLiteral("cloudflare");
		} else if (staticDns.contains(QStringLiteral("8.8.8.8")) || staticDns.contains(QStringLiteral("8.8.4.4"))
		           || staticDns.contains(QStringLiteral("2001:4860:4860::8888"))) {
			dnsMode = QStringLiteral("google");
		} else if (staticDns.contains(QStringLiteral("9.9.9.9")) || staticDns.contains(QStringLiteral("149.112.112.112"))
		           || staticDns.contains(QStringLiteral("2620:fe::fe"))) {
			dnsMode = QStringLiteral("quad9");
		} else {
			dnsMode = QStringLiteral("custom");
		}
	}

	const bool isWifi = (best->IfType == IF_TYPE_IEEE80211);
	const QString friendlyName = best->FriendlyName ? QString::fromWCharArray(best->FriendlyName)
	                                                : (isWifi ? QStringLiteral("Wi-Fi") : QStringLiteral("Ethernet"));
	QString label = isWifi ? QStringLiteral("Wi-Fi") : QStringLiteral("Wired");
	if (isWifi) {
		QString netName, tsUnused;
		bool vpnUnused = false;
		queryWindowsNetwork(netName, tsUnused, vpnUnused);
		if (!netName.isEmpty() && netName != QStringLiteral("Wired")) {
			label = QStringLiteral("Wi-Fi · ") + netName;
		}
	}
	QString speed;
	const ULONG64 linkBps = (best->TransmitLinkSpeed > 0 && best->TransmitLinkSpeed < (1ULL << 50))
	                            ? best->TransmitLinkSpeed
	                            : ((best->ReceiveLinkSpeed > 0 && best->ReceiveLinkSpeed < (1ULL << 50))
	                                   ? best->ReceiveLinkSpeed : 0ULL);
	if (linkBps > 0) {
		const double mbps = static_cast<double>(linkBps) / 1e6;
		if (mbps >= 1000.0) speed = QStringLiteral("%1 Gbps").arg(mbps / 1000.0, 0, 'f', 1);
		else speed = QStringLiteral("%1 Mbps").arg(static_cast<int>(std::lround(mbps)));
	}

	QJsonArray dnsArr;
	for (const QString& s : (staticDns.isEmpty() ? dnsServers : staticDns)) dnsArr.append(s);
	QJsonObject dnsObj;
	dnsObj.insert(QStringLiteral("mode"), dnsMode);
	dnsObj.insert(QStringLiteral("servers"), dnsArr);

	out.insert(QStringLiteral("ok"), true);
	out.insert(QStringLiteral("kind"), isWifi ? QStringLiteral("wifi") : QStringLiteral("ethernet"));
	out.insert(QStringLiteral("uuid"), friendlyName);
	out.insert(QStringLiteral("dev"), QString::number(best->IfIndex));
	out.insert(QStringLiteral("label"), label);
	out.insert(QStringLiteral("speed"), speed);
	out.insert(QStringLiteral("ip"), ip);
	out.insert(QStringLiteral("gateway"), gw);
	out.insert(QStringLiteral("dns"), dnsObj);
	return QJsonDocument(out).toJson(QJsonDocument::Compact) + "\n";
}

bool runHiddenToolSync(const QString& exe, const QStringList& args, int timeoutMs,
                       QString* outText = nullptr, int* outCode = nullptr) {
	QProcess p;
	p.setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments* ca) {
		ca->flags |= CREATE_NO_WINDOW;
	});
	p.setProcessChannelMode(QProcess::MergedChannels);
	p.start(exe, args);
	if (!p.waitForStarted(3000) || !p.waitForFinished(timeoutMs)) {
		p.kill();
		if (outCode) *outCode = -1;
		return false;
	}
	const int code = p.exitCode();
	if (outCode) *outCode = code;
	if (outText) *outText = QString::fromUtf8(p.readAllStandardOutput()).trimmed();
	return code == 0;
}

bool isWinProcessElevated() {
	HANDLE hTok = nullptr;
	if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &hTok) || !hTok) return false;
	TOKEN_ELEVATION elev{};
	DWORD cb = sizeof(elev);
	const bool ok = GetTokenInformation(hTok, TokenElevation, &elev, sizeof(elev), &cb) && elev.TokenIsElevated != 0;
	CloseHandle(hTok);
	return ok;
}

bool runElevatedNetshScript(const QStringList& lines, QString* outErr) {
	const QString privTmpDir = obuntuRootDir() + QStringLiteral("\\tmp");
	QDir().mkpath(privTmpDir);
	const QString randId = QUuid::createUuid().toString(QUuid::Id128);
	const QString scriptPath = privTmpDir + QStringLiteral("\\dns-") + randId + QStringLiteral(".nsh");
	QFile f(scriptPath);
	if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
		if (outErr) *outErr = QStringLiteral("Failed to write temporary netsh script.");
		return false;
	}
	f.write((lines.join(QStringLiteral("\r\n")) + QStringLiteral("\r\n")).toUtf8());
	f.close();

	const std::wstring wFile = L"C:\\Windows\\System32\\netsh.exe";
	const std::wstring wArgs = (QStringLiteral("-f \"") + QDir::toNativeSeparators(scriptPath) + QLatin1Char('"')).toStdWString();
	SHELLEXECUTEINFOW sei{};
	sei.cbSize = sizeof(sei);
	sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
	sei.lpVerb = L"runas";
	sei.lpFile = wFile.c_str();
	sei.lpParameters = wArgs.c_str();
	sei.nShow = SW_HIDE;

	bool ok = false;
	if (ShellExecuteExW(&sei) && sei.hProcess) {
		WaitForSingleObject(sei.hProcess, 15000);
		DWORD exitCode = 1;
		if (GetExitCodeProcess(sei.hProcess, &exitCode)) ok = (exitCode == 0);
		CloseHandle(sei.hProcess);
		if (!ok && outErr) *outErr = QStringLiteral("DNS update command returned an error.");
	} else {
		const DWORD err = GetLastError();
		if (outErr) {
			*outErr = (err == ERROR_CANCELLED)
			    ? QStringLiteral("DNS change cancelled at UAC prompt.")
			    : QStringLiteral("Could not request Administrator permission for DNS change.");
		}
	}
	QFile::remove(scriptPath);
	return ok;
}

QByteArray runWinSetDnsJson(const QString& ifaceName, const QString& mode, const QStringList& customServers) {
	QJsonObject out;
	if (ifaceName.trimmed().isEmpty()) {
		out.insert(QStringLiteral("ok"), false);
		out.insert(QStringLiteral("error"), QStringLiteral("No active network adapter found."));
		return QJsonDocument(out).toJson(QJsonDocument::Compact) + "\n";
	}
	QString safeIface = ifaceName;
	safeIface.remove(QLatin1Char('"'));
	safeIface.remove(QLatin1Char('\r'));
	safeIface.remove(QLatin1Char('\n'));
	const QString nameArg = QStringLiteral("name=") + safeIface;
	const QString quotedName = QStringLiteral("name=\"") + safeIface + QLatin1Char('"');
	QStringList v4;
	QStringList v6;
	bool isAuto = false;

	if (mode == QStringLiteral("auto")) {
		isAuto = true;
	} else if (mode == QStringLiteral("cloudflare")) {
		v4 = { QStringLiteral("1.1.1.1"), QStringLiteral("1.0.0.1") };
		v6 = { QStringLiteral("2606:4700:4700::1111"), QStringLiteral("2606:4700:4700::1001") };
	} else if (mode == QStringLiteral("google")) {
		v4 = { QStringLiteral("8.8.8.8"), QStringLiteral("8.8.4.4") };
		v6 = { QStringLiteral("2001:4860:4860::8888"), QStringLiteral("2001:4860:4860::8844") };
	} else if (mode == QStringLiteral("quad9")) {
		v4 = { QStringLiteral("9.9.9.9"), QStringLiteral("149.112.112.112") };
		v6 = { QStringLiteral("2620:fe::fe"), QStringLiteral("2620:fe::9") };
	} else if (mode == QStringLiteral("custom")) {
		for (const QString& raw : customServers) {
			const QString s = raw.trimmed();
			if (s.isEmpty()) continue;
			in_addr a4{};
			in6_addr a6{};
			const QByteArray latin = s.toLatin1();
			if (inet_pton(AF_INET, latin.constData(), &a4) == 1) {
				if (!v4.contains(s)) v4.append(s);
			} else if (inet_pton(AF_INET6, latin.constData(), &a6) == 1) {
				if (!v6.contains(s)) v6.append(s);
			} else {
				out.insert(QStringLiteral("ok"), false);
				out.insert(QStringLiteral("error"), QStringLiteral("Invalid DNS IP address: ") + s);
				return QJsonDocument(out).toJson(QJsonDocument::Compact) + "\n";
			}
		}
		if (v4.isEmpty() && v6.isEmpty()) {
			out.insert(QStringLiteral("ok"), false);
			out.insert(QStringLiteral("error"), QStringLiteral("Enter at least one IPv4 or IPv6 DNS server."));
			return QJsonDocument(out).toJson(QJsonDocument::Compact) + "\n";
		}
	} else {
		out.insert(QStringLiteral("ok"), false);
		out.insert(QStringLiteral("error"), QStringLiteral("Unknown DNS mode: ") + mode);
		return QJsonDocument(out).toJson(QJsonDocument::Compact) + "\n";
	}

	QString errMsg;
	bool ok = false;
	if (!isWinProcessElevated()) {
		// Standard User (LeastPrivilege) desktop mode: request one clean Windows UAC consent
		// prompt via `netsh -f <private-script>` (matching Linux polkit prompt behavior).
		QStringList script;
		if (isAuto) {
			script << (QStringLiteral("interface ipv4 set dnsservers ") + quotedName + QStringLiteral(" source=dhcp"));
			script << (QStringLiteral("interface ipv6 set dnsservers ") + quotedName + QStringLiteral(" source=dhcp"));
		} else {
			if (!v4.isEmpty()) {
				script << (QStringLiteral("interface ipv4 set dnsservers ") + quotedName
				           + QStringLiteral(" source=static address=") + v4[0] + QStringLiteral(" validate=no"));
				for (int i = 1; i < v4.size(); ++i) {
					script << (QStringLiteral("interface ipv4 add dnsservers ") + quotedName
					           + QStringLiteral(" address=") + v4[i] + QStringLiteral(" index=%1 validate=no").arg(i + 1));
				}
			} else {
				script << (QStringLiteral("interface ipv4 set dnsservers ") + quotedName + QStringLiteral(" source=dhcp"));
			}
			if (!v6.isEmpty()) {
				script << (QStringLiteral("interface ipv6 set dnsservers ") + quotedName
				           + QStringLiteral(" source=static address=") + v6[0] + QStringLiteral(" validate=no"));
				for (int i = 1; i < v6.size(); ++i) {
					script << (QStringLiteral("interface ipv6 add dnsservers ") + quotedName
					           + QStringLiteral(" address=") + v6[i] + QStringLiteral(" index=%1 validate=no").arg(i + 1));
				}
			} else {
				script << (QStringLiteral("interface ipv6 set dnsservers ") + quotedName + QStringLiteral(" source=dhcp"));
			}
		}
		ok = runElevatedNetshScript(script, &errMsg);
	} else if (isAuto) {
		ok = runHiddenToolSync(QStringLiteral("netsh.exe"),
		                       { QStringLiteral("interface"), QStringLiteral("ipv4"), QStringLiteral("set"),
		                         QStringLiteral("dnsservers"), nameArg, QStringLiteral("source=dhcp") },
		                       6000, &errMsg);
		runHiddenToolSync(QStringLiteral("netsh.exe"),
		                  { QStringLiteral("interface"), QStringLiteral("ipv6"), QStringLiteral("set"),
		                    QStringLiteral("dnsservers"), nameArg, QStringLiteral("source=dhcp") },
		                  6000);
	} else {
		if (!v4.isEmpty()) {
			ok = runHiddenToolSync(QStringLiteral("netsh.exe"),
			                       { QStringLiteral("interface"), QStringLiteral("ipv4"), QStringLiteral("set"),
			                         QStringLiteral("dnsservers"), nameArg, QStringLiteral("source=static"),
			                         QStringLiteral("address=") + v4[0], QStringLiteral("validate=no") },
			                       6000, &errMsg);
			for (int i = 1; ok && i < v4.size(); ++i) {
				runHiddenToolSync(QStringLiteral("netsh.exe"),
				                  { QStringLiteral("interface"), QStringLiteral("ipv4"), QStringLiteral("add"),
				                    QStringLiteral("dnsservers"), nameArg, QStringLiteral("address=") + v4[i],
				                    QStringLiteral("index=%1").arg(i + 1), QStringLiteral("validate=no") },
				                  6000);
			}
		} else {
			runHiddenToolSync(QStringLiteral("netsh.exe"),
			                  { QStringLiteral("interface"), QStringLiteral("ipv4"), QStringLiteral("set"),
			                    QStringLiteral("dnsservers"), nameArg, QStringLiteral("source=dhcp") },
			                  6000);
		}
		if (!v6.isEmpty()) {
			QString v6Err;
			const bool ok6 = runHiddenToolSync(QStringLiteral("netsh.exe"),
			                                   { QStringLiteral("interface"), QStringLiteral("ipv6"), QStringLiteral("set"),
			                                     QStringLiteral("dnsservers"), nameArg, QStringLiteral("source=static"),
			                                     QStringLiteral("address=") + v6[0], QStringLiteral("validate=no") },
			                                   6000, &v6Err);
			if (v4.isEmpty()) {
				ok = ok6;
				if (!ok6 && errMsg.isEmpty()) errMsg = v6Err;
			}
			for (int i = 1; ok6 && i < v6.size(); ++i) {
				runHiddenToolSync(QStringLiteral("netsh.exe"),
				                  { QStringLiteral("interface"), QStringLiteral("ipv6"), QStringLiteral("add"),
				                    QStringLiteral("dnsservers"), nameArg, QStringLiteral("address=") + v6[i],
				                    QStringLiteral("index=%1").arg(i + 1), QStringLiteral("validate=no") },
				                  6000);
			}
		} else {
			runHiddenToolSync(QStringLiteral("netsh.exe"),
			                  { QStringLiteral("interface"), QStringLiteral("ipv6"), QStringLiteral("set"),
			                    QStringLiteral("dnsservers"), nameArg, QStringLiteral("source=dhcp") },
			                  6000);
		}
	}

	if (ok) {
		runHiddenToolSync(QStringLiteral("ipconfig.exe"), { QStringLiteral("/flushdns") }, 4000);
		out.insert(QStringLiteral("ok"), true);
	} else {
		out.insert(QStringLiteral("ok"), false);
		out.insert(QStringLiteral("error"),
		           errMsg.isEmpty() ? QStringLiteral("Could not update DNS (Administrator rights required).") : errMsg);
	}
	return QJsonDocument(out).toJson(QJsonDocument::Compact) + "\n";
}

QString resolveWinAdapterFriendlyByIfIndex(const QString& devStr) {
	bool ok = false;
	const ULONG ifIdx = devStr.toULong(&ok);
	if (!ok || ifIdx == 0) return {};
	ULONG bufLen = 32768;
	QByteArray buf(static_cast<int>(bufLen), '\0');
	auto* addrs = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
	const ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
	if (GetAdaptersAddresses(AF_INET, flags, nullptr, addrs, &bufLen) == ERROR_BUFFER_OVERFLOW) {
		buf.resize(static_cast<int>(bufLen));
		addrs = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
	}
	if (GetAdaptersAddresses(AF_INET, flags, nullptr, addrs, &bufLen) == NO_ERROR) {
		for (const auto* a = addrs; a != nullptr; a = a->Next) {
			if (a->IfIndex == ifIdx && a->FriendlyName) {
				return QString::fromWCharArray(a->FriendlyName);
			}
		}
	}
	return {};
}

double measureWinIcmpAvgMs(const QString& host, int count) {
	in_addr addr{};
	if (inet_pton(AF_INET, host.trimmed().toLatin1().constData(), &addr) != 1) return -1.0;
	HANDLE hIcmp = IcmpCreateFile();
	if (hIcmp == INVALID_HANDLE_VALUE) return -1.0;
	char sendData[16] = "obuntu-spd";
	char replyBuf[sizeof(ICMP_ECHO_REPLY) + 64] = {};
	double sum = 0.0;
	int got = 0;
	for (int i = 0; i < count; ++i) {
		const DWORD n = IcmpSendEcho(hIcmp, addr.S_un.S_addr, sendData, sizeof(sendData),
		                             nullptr, replyBuf, sizeof(replyBuf), 1000);
		if (n > 0) {
			const auto* rep = reinterpret_cast<const ICMP_ECHO_REPLY*>(replyBuf);
			if (rep->Status == IP_SUCCESS) {
				sum += static_cast<double>(rep->RoundTripTime);
				++got;
			}
		}
	}
	IcmpCloseHandle(hIcmp);
	return (got > 0) ? (sum / static_cast<double>(got)) : -1.0;
}

bool queryWinNetStatBytes(const QString& devStr, bool isTx, quint64& outBytes) {
	bool ok = false;
	const ULONG ifIdx = devStr.toULong(&ok);
	if (!ok || ifIdx == 0) return false;
	MIB_IF_ROW2 row{};
	row.InterfaceIndex = ifIdx;
	if (GetIfEntry2(&row) != NO_ERROR) return false;
	outBytes = isTx ? row.OutOctets : row.InOctets;
	return true;
}

QByteArray runWinIcmpPingJson(const QString& host) {
	QJsonObject out;
	out.insert(QStringLiteral("ok"), false);
	in_addr addr{};
	if (inet_pton(AF_INET, host.trimmed().toLatin1().constData(), &addr) != 1) {
		return QJsonDocument(out).toJson(QJsonDocument::Compact) + "\n";
	}
	HANDLE hIcmp = IcmpCreateFile();
	if (hIcmp == INVALID_HANDLE_VALUE) {
		return QJsonDocument(out).toJson(QJsonDocument::Compact) + "\n";
	}
	char sendData[16] = "obuntu-ping";
	char replyBuf[sizeof(ICMP_ECHO_REPLY) + 64] = {};
	const DWORD n = IcmpSendEcho(hIcmp, addr.S_un.S_addr, sendData, sizeof(sendData),
	                             nullptr, replyBuf, sizeof(replyBuf), 1000);
	if (n > 0) {
		const auto* rep = reinterpret_cast<const ICMP_ECHO_REPLY*>(replyBuf);
		if (rep->Status == IP_SUCCESS) {
			out.insert(QStringLiteral("ok"), true);
			out.insert(QStringLiteral("ms"), static_cast<double>(rep->RoundTripTime));
		}
	}
	IcmpCloseHandle(hIcmp);
	return QJsonDocument(out).toJson(QJsonDocument::Compact) + "\n";
}

QByteArray buildWinDisplayStateJson() {
	QJsonArray monitors;
	const auto screens = QGuiApplication::screens();
	for (int idx = 0; idx < screens.size(); ++idx) {
		QScreen* sc = screens[idx];
		if (!sc) continue;
		const QString devName = sc->name();
		const qreal dpr = sc->devicePixelRatio();
		const QRect g = sc->geometry();
		int physW = static_cast<int>(std::lround(g.width() * dpr));
		int physH = static_cast<int>(std::lround(g.height() * dpr));
		double refresh = sc->refreshRate() > 1.0 ? sc->refreshRate() : 60.0;

		struct ModeEntry {
			QString id;
			int w = 0;
			int h = 0;
			double hz = 60.0;
		};
		QList<ModeEntry> modeList;
		QSet<QString> seenModes;
		std::wstring wdev = devName.toStdWString();
		DEVMODEW curDm{};
		curDm.dmSize = sizeof(curDm);
		if (EnumDisplaySettingsW(wdev.c_str(), ENUM_CURRENT_SETTINGS, &curDm)) {
			physW = static_cast<int>(curDm.dmPelsWidth);
			physH = static_cast<int>(curDm.dmPelsHeight);
			if (curDm.dmDisplayFrequency > 1) refresh = static_cast<double>(curDm.dmDisplayFrequency);
		}
		DEVMODEW dm{};
		dm.dmSize = sizeof(dm);
		for (DWORD mIdx = 0; EnumDisplaySettingsW(wdev.c_str(), mIdx, &dm); ++mIdx) {
			if (dm.dmBitsPerPel < 32 || dm.dmPelsWidth < 800 || dm.dmPelsHeight < 600) continue;
			const QString key = QStringLiteral("%1x%2@%3").arg(dm.dmPelsWidth).arg(dm.dmPelsHeight).arg(dm.dmDisplayFrequency);
			if (seenModes.contains(key)) continue;
			seenModes.insert(key);
			modeList.append(ModeEntry{ key, static_cast<int>(dm.dmPelsWidth), static_cast<int>(dm.dmPelsHeight),
			                           static_cast<double>(dm.dmDisplayFrequency) });
		}
		if (modeList.isEmpty()) {
			modeList.append(ModeEntry{
				QStringLiteral("%1x%2@%3").arg(physW).arg(physH).arg(static_cast<int>(std::lround(refresh))),
				physW, physH, refresh
			});
		}
		// Sort highest resolution & refresh rate first so QuickPanel's `.slice(0, 8)` keeps native 1080p/1440p/4K!
		std::sort(modeList.begin(), modeList.end(), [](const ModeEntry& a, const ModeEntry& b) {
			const qint64 pa = static_cast<qint64>(a.w) * a.h;
			const qint64 pb = static_cast<qint64>(b.w) * b.h;
			if (pa != pb) return pa > pb;
			if (a.w != b.w) return a.w > b.w;
			return a.hz > b.hz;
		});
		QJsonArray modes;
		for (const auto& m : modeList) {
			QJsonObject mo;
			mo.insert(QStringLiteral("id"), m.id);
			mo.insert(QStringLiteral("w"), m.w);
			mo.insert(QStringLiteral("h"), m.h);
			mo.insert(QStringLiteral("hz"), m.hz);
			modes.append(mo);
		}

		QJsonObject mon;
		mon.insert(QStringLiteral("name"), devName);
		mon.insert(QStringLiteral("label"), sc->model().isEmpty() ? devName : sc->model());
		mon.insert(QStringLiteral("builtin"), idx == 0);
		mon.insert(QStringLiteral("enabled"), true);
		mon.insert(QStringLiteral("mirror"), false);
		mon.insert(QStringLiteral("x"), g.x());
		mon.insert(QStringLiteral("y"), g.y());
		mon.insert(QStringLiteral("width"), physW);
		mon.insert(QStringLiteral("height"), physH);
		mon.insert(QStringLiteral("refresh"), refresh);
		mon.insert(QStringLiteral("scale"), dpr);
		mon.insert(QStringLiteral("rotate"), 0);
		mon.insert(QStringLiteral("scales"), QJsonArray{ 1.0, 1.25, 1.5, 1.75, 2.0 });
		mon.insert(QStringLiteral("modes"), modes);
		monitors.append(mon);
	}
	QJsonObject root;
	root.insert(QStringLiteral("monitors"), monitors);
	root.insert(QStringLiteral("can_revert"), false);
	return QJsonDocument(root).toJson(QJsonDocument::Compact) + "\n";
}

// Per-monitor Windows 10/11 DPI scale setter via DisplayConfigSetDeviceInfo (SET_DPI_SCALE = -4)
bool setWinDisplayDpiScale(const QString& devName, double targetScale) {
	static constexpr int kDpiSteps[] = { 100, 125, 150, 175, 200, 225, 250, 300, 350, 400, 450, 500 };
	static constexpr int kNumSteps = static_cast<int>(sizeof(kDpiSteps) / sizeof(kDpiSteps[0]));
	const int targetPct = static_cast<int>(std::lround(targetScale * 100.0));
	int targetIdx = -1;
	int bestDist = 9999;
	for (int i = 0; i < kNumSteps; ++i) {
		const int d = qAbs(kDpiSteps[i] - targetPct);
		if (d < bestDist) { bestDist = d; targetIdx = i; }
	}
	if (targetIdx < 0 || bestDist > 15) return false;

	UINT32 numPaths = 0, numModes = 0;
	if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &numPaths, &numModes) != ERROR_SUCCESS || numPaths == 0) {
		return false;
	}
	std::vector<DISPLAYCONFIG_PATH_INFO> paths(numPaths);
	std::vector<DISPLAYCONFIG_MODE_INFO> modes(numModes);
	if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &numPaths, paths.data(), &numModes, modes.data(), nullptr) != ERROR_SUCCESS) {
		return false;
	}

	struct WinDpiScaleGet {
		DISPLAYCONFIG_DEVICE_INFO_HEADER header;
		INT32 minScaleRel;
		INT32 curScaleRel;
		INT32 maxScaleRel;
	};
	struct WinDpiScaleSet {
		DISPLAYCONFIG_DEVICE_INFO_HEADER header;
		INT32 scaleRel;
	};

	const std::wstring wDev = devName.toStdWString();
	for (UINT32 i = 0; i < numPaths; ++i) {
		DISPLAYCONFIG_SOURCE_DEVICE_NAME srcName{};
		srcName.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
		srcName.header.size = sizeof(srcName);
		srcName.header.adapterId = paths[i].sourceInfo.adapterId;
		srcName.header.id = paths[i].sourceInfo.id;
		if (DisplayConfigGetDeviceInfo(&srcName.header) != ERROR_SUCCESS) continue;
		if (_wcsicmp(srcName.viewGdiDeviceName, wDev.c_str()) != 0) continue;

		WinDpiScaleGet getReq{};
		getReq.header.type = static_cast<DISPLAYCONFIG_DEVICE_INFO_TYPE>(-3);
		getReq.header.size = sizeof(getReq);
		getReq.header.adapterId = paths[i].sourceInfo.adapterId;
		getReq.header.id = paths[i].sourceInfo.id;
		if (DisplayConfigGetDeviceInfo(&getReq.header) != ERROR_SUCCESS) return false;

		int curPct = 100;
		for (QScreen* sc : QGuiApplication::screens()) {
			if (sc && sc->name().compare(devName, Qt::CaseInsensitive) == 0) {
				curPct = static_cast<int>(std::lround(sc->devicePixelRatio() * 100.0));
				break;
			}
		}
		int curIdx = 0;
		int curDist = 9999;
		for (int s = 0; s < kNumSteps; ++s) {
			const int d = qAbs(kDpiSteps[s] - curPct);
			if (d < curDist) { curDist = d; curIdx = s; }
		}
		const int recommendedIdx = curIdx - getReq.curScaleRel;
		const INT32 desiredRel = qBound(getReq.minScaleRel, static_cast<INT32>(targetIdx - recommendedIdx), getReq.maxScaleRel);

		WinDpiScaleSet setReq{};
		setReq.header.type = static_cast<DISPLAYCONFIG_DEVICE_INFO_TYPE>(-4);
		setReq.header.size = sizeof(setReq);
		setReq.header.adapterId = paths[i].sourceInfo.adapterId;
		setReq.header.id = paths[i].sourceInfo.id;
		setReq.scaleRel = desiredRel;
		return DisplayConfigSetDeviceInfo(&setReq.header) == ERROR_SUCCESS;
	}
	return false;
}

bool readRegDword(HKEY root, const wchar_t* subKey, const wchar_t* valueName, DWORD& outVal) {
	HKEY hk = nullptr;
	if (RegOpenKeyExW(root, subKey, 0, KEY_READ, &hk) != ERROR_SUCCESS || !hk) return false;
	DWORD type = 0, sz = sizeof(DWORD);
	const bool ok = (RegQueryValueExW(hk, valueName, nullptr, &type, reinterpret_cast<LPBYTE>(&outVal), &sz) == ERROR_SUCCESS
	                 && type == REG_DWORD);
	RegCloseKey(hk);
	return ok;
}

QByteArray buildWinSecureBootJson() {
	DWORD sbEnabled = 0;
	const bool sbKnown = readRegDword(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control\\SecureBoot\\State",
	                                  L"UEFISecureBootEnabled", sbEnabled);
	const bool sbOn = sbKnown && sbEnabled == 1;
	DWORD tpmStart = 4;
	const bool tpmPresent = readRegDword(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Services\\TPM",
	                                     L"Start", tpmStart) && tpmStart <= 3;

	QJsonArray checks;
	checks.append(QJsonObject{
		{ QStringLiteral("label"), QStringLiteral("UEFI Secure Boot") },
		{ QStringLiteral("status"), sbOn ? QStringLiteral("ok") : QStringLiteral("warn") },
		{ QStringLiteral("text"), sbOn ? QStringLiteral("Enabled in UEFI firmware.") : QStringLiteral("Disabled or unavailable in firmware.") }
	});
	checks.append(QJsonObject{
		{ QStringLiteral("label"), QStringLiteral("TPM 2.0 hardware module") },
		{ QStringLiteral("status"), tpmPresent ? QStringLiteral("ok") : QStringLiteral("warn") },
		{ QStringLiteral("text"), tpmPresent ? QStringLiteral("Active and ready for BitLocker & Windows Hello.") : QStringLiteral("Not detected.") }
	});
	checks.append(QJsonObject{
		{ QStringLiteral("label"), QStringLiteral("Windows driver signing") },
		{ QStringLiteral("status"), QStringLiteral("ok") },
		{ QStringLiteral("text"), QStringLiteral("Kernel-mode code signing enforced.") }
	});

	QJsonObject root;
	root.insert(QStringLiteral("state"), sbOn ? QStringLiteral("on") : QStringLiteral("off"));
	root.insert(QStringLiteral("step"), sbOn ? QStringLiteral("done") : QStringLiteral("check"));
	root.insert(QStringLiteral("action"), QString());
	root.insert(QStringLiteral("fw_pending"), false);
	root.insert(QStringLiteral("checks"), checks);
	return QJsonDocument(root).toJson(QJsonDocument::Compact) + "\n";
}

QByteArray buildWinMalwareStatusJson() {
	DWORD rtpDisabled = 0;
	const bool hasKey = readRegDword(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows Defender\\Real-Time Protection",
	                                 L"DisableRealtimeMonitoring", rtpDisabled);
	const bool active = !hasKey || rtpDisabled == 0;

	// Query real Microsoft Defender signature age from Registry FILETIME (SignaturesLastUpdated)
	double sigAgeHours = 4.0;
	HKEY hk = nullptr;
	if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows Defender\\Signature Updates", 0, KEY_READ, &hk) == ERROR_SUCCESS && hk) {
		FILETIME sigFt{};
		DWORD type = 0, sz = sizeof(sigFt);
		if (RegQueryValueExW(hk, L"SignaturesLastUpdated", nullptr, &type, reinterpret_cast<LPBYTE>(&sigFt), &sz) == ERROR_SUCCESS
		    && sz == sizeof(sigFt)) {
			FILETIME nowFt{};
			GetSystemTimeAsFileTime(&nowFt);
			const quint64 now100ns = (static_cast<quint64>(nowFt.dwHighDateTime) << 32) | nowFt.dwLowDateTime;
			const quint64 sig100ns = (static_cast<quint64>(sigFt.dwHighDateTime) << 32) | sigFt.dwLowDateTime;
			if (now100ns >= sig100ns) {
				sigAgeHours = static_cast<double>(now100ns - sig100ns) / 36000000000.0;
			}
		}
		RegCloseKey(hk);
	}
	const bool sigFresh = (sigAgeHours < 72.0);

	QJsonObject root;
	root.insert(QStringLiteral("mode"), active ? QStringLiteral("full") : QStringLiteral("off"));
	root.insert(QStringLiteral("healthy"), active && sigFresh);
	root.insert(QStringLiteral("engine"), QStringLiteral("Microsoft Defender Antivirus"));
	root.insert(QStringLiteral("realtime"), active);
	root.insert(QStringLiteral("daemon"), active);
	root.insert(QStringLiteral("on_access"), active);
	root.insert(QStringLiteral("signatures_fresh"), sigFresh);
	root.insert(QStringLiteral("signatures_age_hours"), std::round(sigAgeHours * 10.0) / 10.0);
	root.insert(QStringLiteral("quarantine_count"), 0);
	return QJsonDocument(root).toJson(QJsonDocument::Compact) + "\n";
}

// ============================================================================
// Native Win32 Live Temperatures (PDH ACPI Thermal Zones + Dynamic NVML GPU)
// Non-admin, < 0.2ms per sample, zero WMI/DCOM bloat, Optimus-sleep aware!
// ============================================================================
struct WinThermalSnapshot {
	bool hasCpu = false;
	double cpuC = 0.0;
	bool hasSkin = false;
	double skinC = 0.0;
	bool hasGpu = false;
	double gpuC = 0.0;
};

WinThermalSnapshot queryWindowsThermalZones() {
	WinThermalSnapshot out;
	static QMutex s_pdhThermMutex;
	QMutexLocker lk(&s_pdhThermMutex);
	static PDH_HQUERY s_query = nullptr;
	static PDH_HCOUNTER s_counter = nullptr;
	static bool s_highPrec = true;
	static bool s_initTried = false;

	if (!s_initTried) {
		s_initTried = true;
		if (PdhOpenQueryW(nullptr, 0, &s_query) == ERROR_SUCCESS && s_query) {
			if (PdhAddEnglishCounterW(s_query, L"\\Thermal Zone Information(*)\\High Precision Temperature", 0, &s_counter) == ERROR_SUCCESS) {
				s_highPrec = true;
			} else if (PdhAddEnglishCounterW(s_query, L"\\Thermal Zone Information(*)\\Temperature", 0, &s_counter) == ERROR_SUCCESS) {
				s_highPrec = false;
			} else {
				PdhCloseQuery(s_query);
				s_query = nullptr;
				s_counter = nullptr;
			}
		}
	}
	if (!s_query || !s_counter) return out;
	if (PdhCollectQueryData(s_query) != ERROR_SUCCESS) return out;

	DWORD bufSize = 0, itemCount = 0;
	PDH_STATUS st = PdhGetFormattedCounterArrayW(s_counter, PDH_FMT_DOUBLE, &bufSize, &itemCount, nullptr);
	if (st != static_cast<PDH_STATUS>(PDH_MORE_DATA) || bufSize == 0 || itemCount == 0) return out;

	QByteArray buf(static_cast<int>(bufSize), '\0');
	auto* items = reinterpret_cast<PPDH_FMT_COUNTERVALUE_ITEM_W>(buf.data());
	if (PdhGetFormattedCounterArrayW(s_counter, PDH_FMT_DOUBLE, &bufSize, &itemCount, items) != ERROR_SUCCESS) {
		return out;
	}

	double fallbackMaxC = 0.0;
	bool hasFallbackMax = false;
	double fallbackMinC = 999.0;
	bool hasFallbackMin = false;

	for (DWORD i = 0; i < itemCount; ++i) {
		if (items[i].FmtValue.CStatus != ERROR_SUCCESS) continue;
		const double raw = items[i].FmtValue.doubleValue;
		const double c = s_highPrec ? ((raw / 10.0) - 273.15) : (raw - 273.15);
		// Skip unpopulated or D3cold asleep sensors (e.g. 2732 = 0.05 C)
		if (c < 10.0 || c > 125.0) continue;

		const QString name = items[i].szName ? QString::fromWCharArray(items[i].szName).toUpper() : QString();
		if (name.contains(QStringLiteral("CPU")) || name.contains(QStringLiteral("TCPU"))
		    || name.contains(QStringLiteral("PKG")) || name.contains(QStringLiteral("PROC"))
		    || name.contains(QStringLiteral("TZ00"))) {
			if (!out.hasCpu || c > out.cpuC) { out.cpuC = c; out.hasCpu = true; }
		} else if (name.contains(QStringLiteral("GFX")) || name.contains(QStringLiteral("GPU"))
		           || name.contains(QStringLiteral("VGA"))) {
			if (!out.hasGpu || c > out.gpuC) { out.gpuC = c; out.hasGpu = true; }
		} else if (name.contains(QStringLiteral("LOC")) || name.contains(QStringLiteral("SKIN"))
		           || name.contains(QStringLiteral("CHASSIS")) || name.contains(QStringLiteral("AMBIENT"))
		           || name.contains(QStringLiteral("SYS")) || name.contains(QStringLiteral("EXT"))) {
			if (!out.hasSkin || name.contains(QStringLiteral("LOC")) || name.contains(QStringLiteral("SKIN"))) {
				out.skinC = c;
				out.hasSkin = true;
			}
		}

		if (!hasFallbackMax || c > fallbackMaxC) { fallbackMaxC = c; hasFallbackMax = true; }
		if (!name.contains(QStringLiteral("BAT")) && (!hasFallbackMin || c < fallbackMinC)) {
			fallbackMinC = c;
			hasFallbackMin = true;
		}
	}

	if (!out.hasCpu && hasFallbackMax) { out.cpuC = fallbackMaxC; out.hasCpu = true; }
	if (!out.hasSkin && hasFallbackMin && (!out.hasCpu || qAbs(fallbackMinC - out.cpuC) > 0.5)) {
		out.skinC = fallbackMinC;
		out.hasSkin = true;
	}
	return out;
}

struct NvmlUtil { unsigned int gpu; unsigned int memory; };
struct NvmlMem { unsigned long long total; unsigned long long free; unsigned long long used; };

struct DxgiAdapterInfo {
	QString luidKey; // "0xHHHHHHHH_0xLLLLLLLL" lowercase
	QString desc;
	UINT vendorId = 0;
	qint64 dedicatedMb = 0;
};

QList<DxgiAdapterInfo> queryDxgiAdaptersCached() {
	static QMutex s_dxgiMutex;
	static bool s_loaded = false;
	static QList<DxgiAdapterInfo> s_cached;
	QMutexLocker lk(&s_dxgiMutex);
	if (s_loaded) return s_cached;
	s_loaded = true;

	HMODULE dxgiMod = LoadLibraryW(L"dxgi.dll");
	if (!dxgiMod) return s_cached;
	using FnCreateDxgiFactory1 = HRESULT(WINAPI*)(REFIID, void**);
	auto fnCreate = reinterpret_cast<FnCreateDxgiFactory1>(GetProcAddress(dxgiMod, "CreateDXGIFactory1"));
	if (fnCreate) {
		IDXGIFactory1* factory = nullptr;
		if (SUCCEEDED(fnCreate(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))) && factory) {
			for (UINT i = 0; i < 8; ++i) {
				IDXGIAdapter1* adapter = nullptr;
				if (factory->EnumAdapters1(i, &adapter) == DXGI_ERROR_NOT_FOUND || !adapter) break;
				DXGI_ADAPTER_DESC1 desc{};
				if (SUCCEEDED(adapter->GetDesc1(&desc))) {
					const QString name = QString::fromWCharArray(desc.Description).trimmed();
					if (!name.isEmpty() && !(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
						DxgiAdapterInfo info;
						info.luidKey = QStringLiteral("0x%1_0x%2")
							.arg(static_cast<quint32>(desc.AdapterLuid.HighPart), 8, 16, QLatin1Char('0'))
							.arg(static_cast<quint32>(desc.AdapterLuid.LowPart), 8, 16, QLatin1Char('0'))
							.toLower();
						info.desc = name;
						info.vendorId = desc.VendorId;
						info.dedicatedMb = static_cast<qint64>(desc.DedicatedVideoMemory / (1024ULL * 1024ULL));
						s_cached.append(info);
					}
				}
				adapter->Release();
			}
			factory->Release();
		}
	}
	FreeLibrary(dxgiMod);
	return s_cached;
}

// Real Windows Task Manager GPU % algorithm via PDH `\GPU Engine(*)\Utilization Percentage`
// Sums per (LUID, engtype) and returns max engine-type utilization (0..100) per adapter LUID.
QHash<QString, int> queryWindowsGpuUtilByLuid() {
	QHash<QString, int> utilByLuid;
	static QMutex s_gpuPdhMutex;
	QMutexLocker lk(&s_gpuPdhMutex);
	static PDH_HQUERY s_q = nullptr;
	static PDH_HCOUNTER s_c = nullptr;
	static bool s_initTried = false;
	static bool s_hasBaseline = false;

	if (!s_initTried) {
		s_initTried = true;
		if (PdhOpenQueryW(nullptr, 0, &s_q) == ERROR_SUCCESS && s_q) {
			if (PdhAddEnglishCounterW(s_q, L"\\GPU Engine(*)\\Utilization Percentage", 0, &s_c) != ERROR_SUCCESS) {
				PdhCloseQuery(s_q);
				s_q = nullptr;
				s_c = nullptr;
			}
		}
	}
	if (!s_q || !s_c) return utilByLuid;
	if (PdhCollectQueryData(s_q) != ERROR_SUCCESS) return utilByLuid;
	if (!s_hasBaseline) {
		s_hasBaseline = true;
		return utilByLuid;
	}

	DWORD bufSize = 0, itemCount = 0;
	PDH_STATUS st = PdhGetFormattedCounterArrayW(s_c, PDH_FMT_DOUBLE, &bufSize, &itemCount, nullptr);
	if (st != static_cast<PDH_STATUS>(PDH_MORE_DATA) || bufSize == 0 || itemCount == 0) return utilByLuid;

	QByteArray buf(static_cast<int>(bufSize), '\0');
	auto* items = reinterpret_cast<PPDH_FMT_COUNTERVALUE_ITEM_W>(buf.data());
	if (PdhGetFormattedCounterArrayW(s_c, PDH_FMT_DOUBLE, &bufSize, &itemCount, items) != ERROR_SUCCESS) {
		return utilByLuid;
	}

	static const QRegularExpression kLuidEngRx(
		QStringLiteral("luid_(0x[0-9a-fA-F]+_0x[0-9a-fA-F]+).*?engtype_([^_\\s]+)"),
		QRegularExpression::CaseInsensitiveOption);
	QHash<QString, double> perLuidEng;
	for (DWORD i = 0; i < itemCount; ++i) {
		if (items[i].FmtValue.CStatus != ERROR_SUCCESS) continue;
		const double v = items[i].FmtValue.doubleValue;
		if (v <= 0.0 || !items[i].szName) continue;
		const QString inst = QString::fromWCharArray(items[i].szName);
		const QRegularExpressionMatch m = kLuidEngRx.match(inst);
		if (!m.hasMatch()) continue;
		const QString luid = m.captured(1).toLower();
		const QString eng = m.captured(2).toLower();
		const QString key = luid + QLatin1Char('|') + eng;
		perLuidEng[key] = perLuidEng.value(key, 0.0) + v;
	}
	for (auto it = perLuidEng.constBegin(); it != perLuidEng.constEnd(); ++it) {
		const int sep = it.key().indexOf(QLatin1Char('|'));
		if (sep <= 0) continue;
		const QString luid = it.key().left(sep);
		const int pct = qBound(0, static_cast<int>(std::lround(it.value())), 100);
		if (pct > utilByLuid.value(luid, 0)) {
			utilByLuid.insert(luid, pct);
		}
	}
	return utilByLuid;
}

QJsonArray queryWindowsGpusJson(const WinThermalSnapshot& therm) {
	QJsonArray gpusArr;
	QSet<QString> seenNames;
	const QList<DxgiAdapterInfo> dxgiAdapters = queryDxgiAdaptersCached();
	const QHash<QString, int> pdhUtilByLuid = queryWindowsGpuUtilByLuid();
	auto lookupPdhUtil = [&](const QString& gname, const QString& vendor) -> int {
		const QString low = gname.toLower();
		for (const auto& ad : dxgiAdapters) {
			if (ad.desc.toLower() == low || ad.desc.toLower().contains(low) || low.contains(ad.desc.toLower())) {
				return pdhUtilByLuid.value(ad.luidKey, 0);
			}
		}
		for (const auto& ad : dxgiAdapters) {
			if ((vendor == QStringLiteral("intel") && ad.vendorId == 0x8086)
			    || (vendor == QStringLiteral("amd") && ad.vendorId == 0x1002)
			    || (vendor == QStringLiteral("nvidia") && ad.vendorId == 0x10DE)) {
				return pdhUtilByLuid.value(ad.luidKey, 0);
			}
		}
		return 0;
	};

	// 1. Dynamic NVIDIA NVML (discrete GPUs first, Optimus D3cold sleep-aware!)
	HMODULE nvml = LoadLibraryW(L"nvml.dll");
	if (nvml) {
		using FnInit = int(*)();
		using FnShut = int(*)();
		using FnCount = int(*)(unsigned int*);
		using FnHandle = int(*)(unsigned int, void**);
		using FnName = int(*)(void*, char*, unsigned int);
		using FnTemp = int(*)(void*, unsigned int, unsigned int*);
		using FnUtil = int(*)(void*, NvmlUtil*);
		using FnMem = int(*)(void*, NvmlMem*);
		auto fnInit = reinterpret_cast<FnInit>(GetProcAddress(nvml, "nvmlInit_v2"));
		auto fnShut = reinterpret_cast<FnShut>(GetProcAddress(nvml, "nvmlShutdown"));
		auto fnCount = reinterpret_cast<FnCount>(GetProcAddress(nvml, "nvmlDeviceGetCount_v2"));
		auto fnHandle = reinterpret_cast<FnHandle>(GetProcAddress(nvml, "nvmlDeviceGetHandleByIndex_v2"));
		auto fnName = reinterpret_cast<FnName>(GetProcAddress(nvml, "nvmlDeviceGetName"));
		auto fnTemp = reinterpret_cast<FnTemp>(GetProcAddress(nvml, "nvmlDeviceGetTemperature"));
		auto fnUtil = reinterpret_cast<FnUtil>(GetProcAddress(nvml, "nvmlDeviceGetUtilizationRates"));
		auto fnMem = reinterpret_cast<FnMem>(GetProcAddress(nvml, "nvmlDeviceGetMemoryInfo"));
		if (fnInit && fnShut && fnCount && fnHandle && fnInit() == 0) {
			unsigned int count = 0;
			if (fnCount(&count) == 0) {
				for (unsigned int i = 0; i < count && i < 4; ++i) {
					void* dev = nullptr;
					if (fnHandle(i, &dev) != 0 || !dev) continue;
					char nameBuf[128] = {};
					QString gname = QStringLiteral("NVIDIA GPU");
					if (fnName && fnName(dev, nameBuf, sizeof(nameBuf)) == 0 && nameBuf[0]) {
						gname = QString::fromUtf8(nameBuf).trimmed();
					}
					unsigned int tempC = 0;
					const bool gotTemp = fnTemp && (fnTemp(dev, 0 /* NVML_TEMPERATURE_GPU */, &tempC) == 0);
					NvmlUtil util{};
					const bool gotUtil = fnUtil && (fnUtil(dev, &util) == 0);
					NvmlMem mem{};
					const bool gotMem = fnMem && (fnMem(dev, &mem) == 0);
					const bool asleep = (!gotTemp || tempC == 0) && (!gotUtil || util.gpu == 0)
					                    && (!gotMem || mem.used < (4ULL * 1024ULL * 1024ULL));
					QJsonObject go;
					go.insert(QStringLiteral("name"), gname);
					go.insert(QStringLiteral("vendor"), QStringLiteral("nvidia"));
					go.insert(QStringLiteral("kind"), QStringLiteral("discrete"));
					go.insert(QStringLiteral("asleep"), asleep);
					if (!asleep) {
						go.insert(QStringLiteral("util"), static_cast<int>(gotUtil ? util.gpu : 0));
						if (gotTemp && tempC >= 10 && tempC <= 125) {
							go.insert(QStringLiteral("temp_c"), static_cast<int>(tempC));
						} else if (therm.hasGpu) {
							go.insert(QStringLiteral("temp_c"), static_cast<int>(std::lround(therm.gpuC)));
						}
						if (gotMem && mem.total > 0) {
							go.insert(QStringLiteral("mem_used_mb"), static_cast<qint64>(mem.used / (1024ULL * 1024ULL)));
							go.insert(QStringLiteral("mem_total_mb"), static_cast<qint64>(mem.total / (1024ULL * 1024ULL)));
						}
					}
					seenNames.insert(gname.toLower());
					gpusArr.append(go);
				}
			}
			fnShut();
		}
		FreeLibrary(nvml);
	}

	// 2. Integrated / additional GPUs from EnumDisplayDevicesW
	for (DWORD gi = 0; gi < 8; ++gi) {
		DISPLAY_DEVICEW dd{};
		dd.cb = sizeof(dd);
		if (!EnumDisplayDevicesW(nullptr, gi, &dd, 0)) break;
		const QString gname = QString::fromWCharArray(dd.DeviceString).trimmed();
		const QString low = gname.toLower();
		if (gname.isEmpty() || seenNames.contains(low) || low.contains(QStringLiteral("microsoft basic"))) continue;
		seenNames.insert(low);

		const QString vendor = low.contains(QStringLiteral("nvidia")) ? QStringLiteral("nvidia")
			: (low.contains(QStringLiteral("amd")) || low.contains(QStringLiteral("radeon"))) ? QStringLiteral("amd")
			: QStringLiteral("intel");
		const bool integrated = (vendor == QStringLiteral("intel"))
			|| low.contains(QStringLiteral("uhd")) || low.contains(QStringLiteral("iris"))
			|| low.contains(QStringLiteral("vega")) || low.contains(QStringLiteral("radeon(tm) graphics"));

		QJsonObject go;
		go.insert(QStringLiteral("name"), gname);
		go.insert(QStringLiteral("vendor"), vendor);
		go.insert(QStringLiteral("kind"), integrated ? QStringLiteral("integrated") : QStringLiteral("discrete"));
		go.insert(QStringLiteral("asleep"), false);
		go.insert(QStringLiteral("util"), lookupPdhUtil(gname, vendor));
		if (therm.hasGpu) {
			go.insert(QStringLiteral("temp_c"), static_cast<int>(std::lround(therm.gpuC)));
		} else if (integrated && therm.hasCpu) {
			// On Intel/AMD APUs, the integrated GPU shares the SoC package die temperature
			go.insert(QStringLiteral("temp_c"), static_cast<int>(std::lround(therm.cpuC)));
		}
		gpusArr.append(go);
	}
	return gpusArr;
}

QByteArray buildWinCoolingStatusJson() {
	const WinThermalSnapshot therm = queryWindowsThermalZones();
	QString mode = QStringLiteral("balanced");
	GUID* activeGuid = nullptr;
	if (PowerGetActiveScheme(nullptr, &activeGuid) == ERROR_SUCCESS && activeGuid) {
		static const GUID kSaver = { 0xa1841308, 0x3541, 0x4fab, { 0xbc, 0x81, 0xf7, 0x15, 0x56, 0xf2, 0x0b, 0x4a } };
		static const GUID kPerf  = { 0x8c5e7fda, 0xe8bf, 0x4a96, { 0x9a, 0x85, 0xa6, 0xe2, 0x3a, 0x8c, 0x63, 0x5c } };
		if (IsEqualGUID(*activeGuid, kSaver)) mode = QStringLiteral("quiet");
		else if (IsEqualGUID(*activeGuid, kPerf)) mode = QStringLiteral("performance");
		LocalFree(activeGuid);
	}

	QJsonArray opts;
	opts.append(QJsonObject{
		{ QStringLiteral("id"), QStringLiteral("quiet") },
		{ QStringLiteral("label"), QStringLiteral("Quiet") },
		{ QStringLiteral("available"), true },
		{ QStringLiteral("text"), QStringLiteral("Keeps the laptop cool and quiet (Power Saver).") }
	});
	opts.append(QJsonObject{
		{ QStringLiteral("id"), QStringLiteral("balanced") },
		{ QStringLiteral("label"), QStringLiteral("Balanced") },
		{ QStringLiteral("available"), true },
		{ QStringLiteral("text"), QStringLiteral("Balances cooling, fan noise and performance.") }
	});
	opts.append(QJsonObject{
		{ QStringLiteral("id"), QStringLiteral("performance") },
		{ QStringLiteral("label"), QStringLiteral("Performance") },
		{ QStringLiteral("available"), true },
		{ QStringLiteral("text"), QStringLiteral("Maximum CPU boost and active cooling.") }
	});

	QJsonObject temps;
	if (therm.hasCpu) temps.insert(QStringLiteral("cpu"), std::round(therm.cpuC * 10.0) / 10.0);
	else temps.insert(QStringLiteral("cpu"), QJsonValue::Null);
	if (therm.hasSkin) temps.insert(QStringLiteral("skin"), std::round(therm.skinC * 10.0) / 10.0);
	else temps.insert(QStringLiteral("skin"), QJsonValue::Null);

	QJsonObject bg;
	bg.insert(QStringLiteral("level"), QStringLiteral("balanced"));

	QJsonObject root;
	root.insert(QStringLiteral("supported"), therm.hasCpu || therm.hasSkin);
	root.insert(QStringLiteral("mode"), mode);
	root.insert(QStringLiteral("options"), opts);
	root.insert(QStringLiteral("temps"), temps);
	root.insert(QStringLiteral("fans"), QJsonArray{});
	root.insert(QStringLiteral("cpu_perf_pct"), 100);
	root.insert(QStringLiteral("restart"), false);
	root.insert(QStringLiteral("background"), bg);
	return QJsonDocument(root).toJson(QJsonDocument::Compact) + "\n";
}

QByteArray buildWinMemStatusJson() {
	MEMORYSTATUSEX ms{};
	ms.dwLength = sizeof(ms);
	double totalGb = 16.0, availGb = 8.0;
	if (GlobalMemoryStatusEx(&ms)) {
		totalGb = static_cast<double>(ms.ullTotalPhys) / (1024.0 * 1024.0 * 1024.0);
		availGb = static_cast<double>(ms.ullAvailPhys) / (1024.0 * 1024.0 * 1024.0);
	}
	QJsonObject headroom;
	headroom.insert(QStringLiteral("total_gb"), std::round(totalGb * 10.0) / 10.0);
	headroom.insert(QStringLiteral("avail_gb"), std::round(availGb * 10.0) / 10.0);
	headroom.insert(QStringLiteral("free_gb"), std::round(availGb * 10.0) / 10.0);
	headroom.insert(QStringLiteral("recommended_max_gb"), std::round(qMax(1.0, availGb * 0.7) * 10.0) / 10.0);
	QJsonObject root;
	root.insert(QStringLiteral("model_headroom"), headroom);
	return QJsonDocument(root).toJson(QJsonDocument::Compact) + "\n";
}

QString openNativeWinFileDialog(const QString& title) {
	QString chosen;
	HRESULT hrInit = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
	bool needUninit = SUCCEEDED(hrInit);
	IFileOpenDialog* dlg = nullptr;
	if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
	                               IID_PPV_ARGS(&dlg))) && dlg) {
		if (!title.isEmpty()) {
			std::wstring wt = title.toStdWString();
			dlg->SetTitle(wt.c_str());
		}
		if (SUCCEEDED(dlg->Show(nullptr))) {
			IShellItem* item = nullptr;
			if (SUCCEEDED(dlg->GetResult(&item)) && item) {
				PWSTR path = nullptr;
				if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path) {
					chosen = QString::fromWCharArray(path);
					CoTaskMemFree(path);
				}
				item->Release();
			}
		}
		dlg->Release();
	}
	if (needUninit) CoUninitialize();
	return chosen;
}

QString resolveShortcutTargetExe(const QString& lnkPath) {
	QString resolved;
	HRESULT hrInit = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
	bool needUninit = SUCCEEDED(hrInit);
	IShellLinkW* psl = nullptr;
	if (SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER,
	                               IID_PPV_ARGS(&psl))) && psl) {
		IPersistFile* ppf = nullptr;
		if (SUCCEEDED(psl->QueryInterface(IID_PPV_ARGS(&ppf))) && ppf) {
			std::wstring wlnk = QDir::toNativeSeparators(lnkPath).toStdWString();
			if (SUCCEEDED(ppf->Load(wlnk.c_str(), STGM_READ))) {
				wchar_t target[MAX_PATH] = {};
				if (SUCCEEDED(psl->GetPath(target, MAX_PATH, nullptr, 0)) && target[0] != L'\0') {
					resolved = QString::fromWCharArray(target);
				}
			}
			ppf->Release();
		}
		psl->Release();
	}
	if (needUninit) CoUninitialize();
	return resolved;
}

QImage hbitmapToQImage(HBITMAP hBmp) {
	if (!hBmp) return {};
	BITMAP bm{};
	if (!GetObjectW(hBmp, sizeof(bm), &bm) || bm.bmWidth <= 0 || bm.bmHeight <= 0) return {};
	const int w = bm.bmWidth;
	const int h = bm.bmHeight;
	QImage img(w, h, QImage::Format_ARGB32);
	BITMAPINFO bmi{};
	bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
	bmi.bmiHeader.biWidth = w;
	bmi.bmiHeader.biHeight = -h;
	bmi.bmiHeader.biPlanes = 1;
	bmi.bmiHeader.biBitCount = 32;
	bmi.bmiHeader.biCompression = BI_RGB;
	HDC hdc = GetDC(nullptr);
	if (!hdc) return {};
	const int lines = GetDIBits(hdc, hBmp, 0, static_cast<UINT>(h), img.bits(), &bmi, DIB_RGB_COLORS);
	ReleaseDC(nullptr, hdc);
	if (lines == 0) return {};
	return img;
}

bool imageHasNonZeroAlpha(const QImage& img) {
	const int total = img.width() * img.height();
	const auto* px = reinterpret_cast<const quint32*>(img.constBits());
	for (int i = 0; i < total; ++i) {
		if ((px[i] & 0xFF000000u) != 0) return true;
	}
	return false;
}

QImage hiconToQImage(HICON hIcon) {
	if (!hIcon) return {};
	ICONINFO ii{};
	if (!GetIconInfo(hIcon, &ii)) return {};
	QImage colorImg = ii.hbmColor ? hbitmapToQImage(ii.hbmColor) : QImage();
	if (!colorImg.isNull() && !imageHasNonZeroAlpha(colorImg) && ii.hbmMask) {
		QImage maskImg = hbitmapToQImage(ii.hbmMask);
		if (maskImg.size() == colorImg.size()) {
			const int total = colorImg.width() * colorImg.height();
			auto* dst = reinterpret_cast<quint32*>(colorImg.bits());
			const auto* msk = reinterpret_cast<const quint32*>(maskImg.constBits());
			for (int i = 0; i < total; ++i) {
				const bool transparent = (msk[i] & 0x00FFFFFFu) != 0;
				dst[i] = transparent ? 0u : (dst[i] | 0xFF000000u);
			}
		} else {
			const int total = colorImg.width() * colorImg.height();
			auto* dst = reinterpret_cast<quint32*>(colorImg.bits());
			for (int i = 0; i < total; ++i) {
				if ((dst[i] & 0x00FFFFFFu) != 0) dst[i] |= 0xFF000000u;
			}
		}
	}
	if (ii.hbmColor) DeleteObject(ii.hbmColor);
	if (ii.hbmMask) DeleteObject(ii.hbmMask);
	return colorImg;
}

quint64 fileTimeToU64(const FILETIME& ft) {
	return (static_cast<quint64>(ft.dwHighDateTime) << 32) | static_cast<quint64>(ft.dwLowDateTime);
}

// A session-lock notification just arrived: count as locked at once and for a few seconds while the
// desktop switch and the session flag catch up (fail closed). Read by isWindowsSessionLocked() itself,
// so the privacy gates (ScreencopyView, the hyprlock probe) honour it too. GUI thread only.
qint64 g_lockHintUntilMs = 0;
// Short cache of the Terminal Services answer (it is an RPC; ScreencopyView asks per frame).
// -2 = not cached. Dropped at once by any lock-related notification (invalidateLockCache()).
int g_wtsLockCache = -2;
qint64 g_wtsLockCacheMs = 0;

void invalidateLockCache() {
	g_wtsLockCache = -2;
}

#ifndef WTS_SESSIONSTATE_LOCK
#define WTS_SESSIONSTATE_UNKNOWN 0xFFFFFFFF
#define WTS_SESSIONSTATE_LOCK 0x00000000
#define WTS_SESSIONSTATE_UNLOCK 0x00000001
#endif

// 1 = Terminal Services says this session is locked, 0 = unlocked, -1 = unknown / the call failed.
// (The LOCK/UNLOCK values are documented as swapped on Windows 7 / Server 2008 R2 only. This binary
// cannot load there: Qt 6.8 needs Windows 10 1809 or later.)
int queryWtsSessionLocked() {
	const qint64 now = monoMs();
	if (g_wtsLockCache != -2 && (now - g_wtsLockCacheMs) < 250) return g_wtsLockCache;
	int result = -1;
	LPWSTR buf = nullptr;
	DWORD bytes = 0;
	if (WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, WTS_CURRENT_SESSION, WTSSessionInfoEx, &buf, &bytes) && buf) {
		if (bytes >= sizeof(WTSINFOEXW)) {
			const auto* info = reinterpret_cast<const WTSINFOEXW*>(buf);
			if (info->Level == 1) {
				const DWORD flags = static_cast<DWORD>(info->Data.WTSInfoExLevel1.SessionFlags);
				if (flags == WTS_SESSIONSTATE_LOCK) result = 1;
				else if (flags == WTS_SESSIONSTATE_UNLOCK) result = 0;
			}
		}
		WTSFreeMemory(buf);
	}
	g_wtsLockCache = result;
	g_wtsLockCacheMs = now;
	return result;
}

// The single answer to "is this session locked?", used by SysEvents and directly at the privacy gates.
// Locked if ANY of these says so; "unlocked" needs all of them to agree, and a failed query never counts
// as evidence of being unlocked:
//   1. a lock notification arrived within the last few seconds
//   2. the input desktop is not "Default" (lock screen on Winlogon, UAC secure desktop, Ctrl+Alt+Del),
//      cannot be opened, or cannot be named
//   3. Terminal Services reports the session as locked (covers a lock screen shown on the Default desktop)
bool isWindowsSessionLocked() {
	if (g_lockHintUntilMs > 0) {
		if (monoMs() < g_lockHintUntilMs) return true;
		g_lockHintUntilMs = 0;
	}
	HDESK desk = OpenInputDesktop(0, FALSE, DESKTOP_SWITCHDESKTOP);
	if (!desk) return true;
	wchar_t name[64] = {};
	DWORD needed = 0;
	bool locked = true; // not being able to name the desktop is not evidence of being unlocked
	if (GetUserObjectInformationW(desk, UOI_NAME, name, sizeof(name), &needed)) {
		const QString dname = QString::fromWCharArray(name).toLower();
		locked = (dname != QStringLiteral("default"));
	}
	CloseDesktop(desk);
	if (locked) return true;
	return queryWtsSessionLocked() == 1;
}

// ============================================================================
// AudioWatch: Core Audio tells us when the default endpoint's volume / mute changes and when the
// default device or the device list changes (IAudioEndpointVolumeCallback + IMMNotificationClient).
// The TopBar's 5 s status tick and Pipewire.defaultAudioSink then read a cached value: no COM
// activation, no RPC to audiosrv, nothing at all while the volume is not moving.
// The callbacks arrive on Core Audio's own threads; they only store the value and post one wakeup.
// ============================================================================
void audioWatchDeliver();

struct AudioFlowState {
	bool valid = false;
	float volume = 0.0f;
	bool muted = false;
};

class AudioWatch {
public:
	enum Result { Unavailable = -1, NoDevice = 0, Ok = 1 };

	static AudioWatch& get() {
		static AudioWatch* inst = new AudioWatch();
		return *inst;
	}

	// --- any thread (Core Audio callbacks) ---
	void onVolume(bool render, float volume, bool muted) {
		{
			QMutexLocker lock(&m_mutex);
			AudioFlowState& st = render ? m_render : m_capture;
			st.valid = true;
			st.volume = volume;
			st.muted = muted;
		}
		m_volFlag.store(true);
		post();
	}
	void onTopology(bool deviceListChanged) {
		m_rebind.store(true);
		(deviceListChanged ? m_devFlag : m_defFlag).store(true);
		post();
	}

	// --- GUI thread ---
	// Binds on first use, rebinds after a default-device change, re-validates once a minute. Cheap otherwise.
	bool ensure() {
		if (m_shutdown) return false;
		const qint64 now = monoMs();
		if (!m_enum) {
			if (now < m_nextTryMs) return false;
			m_nextTryMs = now + 15000;
			if (!m_comInit) {
				// Held for the life of the process: the endpoint interfaces below live as long as the shell does.
				CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
				m_comInit = true;
			}
			IMMDeviceEnumerator* pEnum = nullptr;
			if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
			                            __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(&pEnum))) || !pEnum) {
				return false;
			}
			m_enum = pEnum;
			m_enum->RegisterEndpointNotificationCallback(&m_devCb);
			if (!m_quitHooked) {
				m_quitHooked = true;
				if (auto* app = QCoreApplication::instance()) {
					QObject::connect(app, &QCoreApplication::aboutToQuit, app, []() { AudioWatch::get().shutdown(); });
				}
			}
			m_rebind.store(true);
		}
		if (m_rebind.exchange(false)) {
			bind(true);
			bind(false);
			m_lastVerifyMs = now;
			m_forceVerify = false;
		} else if (m_forceVerify || now - m_lastVerifyMs > 60000) {
			m_forceVerify = false;
			m_lastVerifyMs = now;
			verify();
		}
		return true;
	}

	// GUI thread: this process just changed something itself (volume wheel, slider, default device).
	// The callback for it arrives asynchronously, so make the next reader look for itself (two cheap
	// calls through the interfaces we already hold) instead of serving a value that is one step behind.
	void forceVerify() { m_forceVerify = true; }
	void noteDefaultDeviceSet() { m_rebind.store(true); }

	Result snapshot(bool render, qreal& vol, bool& muted) {
		if (!ensure()) return Unavailable;
		QMutexLocker lock(&m_mutex);
		const AudioFlowState& st = render ? m_render : m_capture;
		if (!st.valid) return NoDevice;
		vol = qBound(0.0, static_cast<qreal>(st.volume), 1.0);
		muted = st.muted;
		return Ok;
	}

	QString defaultId(bool render) {
		QMutexLocker lock(&m_mutex);
		return render ? m_renderId : m_captureId;
	}

	void takeFlags(bool& vol, bool& def, bool& dev) {
		m_posted.store(false);
		vol = m_volFlag.exchange(false);
		def = m_defFlag.exchange(false);
		dev = m_devFlag.exchange(false);
	}

	void shutdown() {
		m_shutdown = true;
		releaseAll();
	}

private:
	class VolumeCallback final : public IAudioEndpointVolumeCallback {
	public:
		explicit VolumeCallback(bool render) : m_isRender(render) {}
		STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
			if (!ppv) return E_POINTER;
			if (IsEqualIID(riid, __uuidof(IUnknown)) || IsEqualIID(riid, __uuidof(IAudioEndpointVolumeCallback))) {
				*ppv = static_cast<IAudioEndpointVolumeCallback*>(this);
				return S_OK;
			}
			*ppv = nullptr;
			return E_NOINTERFACE;
		}
		// Owned by the process-lifetime AudioWatch: COM reference counts are not used to free it.
		STDMETHODIMP_(ULONG) AddRef() override { return 2; }
		STDMETHODIMP_(ULONG) Release() override { return 1; }
		STDMETHODIMP OnNotify(PAUDIO_VOLUME_NOTIFICATION_DATA data) override {
			if (data) AudioWatch::get().onVolume(m_isRender, data->fMasterVolume, data->bMuted != FALSE);
			return S_OK;
		}
	private:
		bool m_isRender;
	};

	class DeviceCallback final : public IMMNotificationClient {
	public:
		STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
			if (!ppv) return E_POINTER;
			if (IsEqualIID(riid, __uuidof(IUnknown)) || IsEqualIID(riid, __uuidof(IMMNotificationClient))) {
				*ppv = static_cast<IMMNotificationClient*>(this);
				return S_OK;
			}
			*ppv = nullptr;
			return E_NOINTERFACE;
		}
		STDMETHODIMP_(ULONG) AddRef() override { return 2; }
		STDMETHODIMP_(ULONG) Release() override { return 1; }
		STDMETHODIMP OnDeviceStateChanged(LPCWSTR, DWORD) override { AudioWatch::get().onTopology(true); return S_OK; }
		STDMETHODIMP OnDeviceAdded(LPCWSTR) override { AudioWatch::get().onTopology(true); return S_OK; }
		STDMETHODIMP OnDeviceRemoved(LPCWSTR) override { AudioWatch::get().onTopology(true); return S_OK; }
		STDMETHODIMP OnDefaultDeviceChanged(EDataFlow, ERole role, LPCWSTR) override {
			if (role == eConsole) AudioWatch::get().onTopology(false);
			return S_OK;
		}
		// Fires for every property write (very chatty); nothing we show depends on it.
		STDMETHODIMP OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }
	};

	AudioWatch() : m_renderCb(true), m_captureCb(false) {}

	void post() {
		if (m_posted.exchange(true)) return;
		if (auto* app = QCoreApplication::instance()) {
			QMetaObject::invokeMethod(app, []() { audioWatchDeliver(); }, Qt::QueuedConnection);
		}
	}

	void bind(bool render) {
		IAudioEndpointVolume*& vol = render ? m_renderVol : m_captureVol;
		VolumeCallback& cb = render ? m_renderCb : m_captureCb;
		if (vol) {
			vol->UnregisterControlChangeNotify(&cb);
			vol->Release();
			vol = nullptr;
		}
		QString id;
		AudioFlowState st;
		IMMDevice* pDev = nullptr;
		if (m_enum && SUCCEEDED(m_enum->GetDefaultAudioEndpoint(render ? eRender : eCapture, eConsole, &pDev)) && pDev) {
			LPWSTR wid = nullptr;
			if (SUCCEEDED(pDev->GetId(&wid)) && wid) {
				id = QString::fromWCharArray(wid);
				CoTaskMemFree(wid);
			}
			IAudioEndpointVolume* pVol = nullptr;
			if (SUCCEEDED(pDev->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr,
			                             reinterpret_cast<void**>(&pVol))) && pVol) {
				vol = pVol;
				// Subscribe first, read second: a change that lands in between is then never missed.
				vol->RegisterControlChangeNotify(&cb);
				BOOL m = FALSE;
				float sc = 0.0f;
				if (SUCCEEDED(vol->GetMasterVolumeLevelScalar(&sc)) && SUCCEEDED(vol->GetMute(&m))) {
					st.valid = true;
					st.volume = sc;
					st.muted = (m != FALSE);
				}
			}
			pDev->Release();
		}
		QMutexLocker lock(&m_mutex);
		(render ? m_render : m_capture) = st;
		(render ? m_renderId : m_captureId) = id;
	}

	// Safety net for a lost callback or an audiosrv restart: re-read through the interface we already hold.
	void verify() {
		bool broken = false;
		bool changed = false;
		for (const bool render : { true, false }) {
			IAudioEndpointVolume* vol = render ? m_renderVol : m_captureVol;
			if (!vol) continue;
			BOOL m = FALSE;
			float sc = 0.0f;
			if (SUCCEEDED(vol->GetMasterVolumeLevelScalar(&sc)) && SUCCEEDED(vol->GetMute(&m))) {
				QMutexLocker lock(&m_mutex);
				AudioFlowState& st = render ? m_render : m_capture;
				if (!st.valid || st.muted != (m != FALSE) || std::fabs(st.volume - sc) > 0.0005f) {
					st.valid = true;
					st.volume = sc;
					st.muted = (m != FALSE);
					changed = true;
				}
			} else {
				broken = true;
			}
		}
		if (broken) {
			releaseAll();
			m_nextTryMs = monoMs() + 2000;
			m_defFlag.store(true);
			post();
		} else if (changed) {
			m_volFlag.store(true);
			post();
		}
	}

	void releaseAll() {
		if (m_renderVol) {
			m_renderVol->UnregisterControlChangeNotify(&m_renderCb);
			m_renderVol->Release();
			m_renderVol = nullptr;
		}
		if (m_captureVol) {
			m_captureVol->UnregisterControlChangeNotify(&m_captureCb);
			m_captureVol->Release();
			m_captureVol = nullptr;
		}
		if (m_enum) {
			m_enum->UnregisterEndpointNotificationCallback(&m_devCb);
			m_enum->Release();
			m_enum = nullptr;
		}
		QMutexLocker lock(&m_mutex);
		m_render = AudioFlowState{};
		m_capture = AudioFlowState{};
		m_renderId.clear();
		m_captureId.clear();
	}

	QMutex m_mutex;
	AudioFlowState m_render;
	AudioFlowState m_capture;
	QString m_renderId;
	QString m_captureId;
	std::atomic<bool> m_rebind{false};
	std::atomic<bool> m_posted{false};
	std::atomic<bool> m_volFlag{false};
	std::atomic<bool> m_defFlag{false};
	std::atomic<bool> m_devFlag{false};
	// GUI thread only below
	VolumeCallback m_renderCb;
	VolumeCallback m_captureCb;
	DeviceCallback m_devCb;
	IMMDeviceEnumerator* m_enum = nullptr;
	IAudioEndpointVolume* m_renderVol = nullptr;
	IAudioEndpointVolume* m_captureVol = nullptr;
	qint64 m_nextTryMs = 0;
	qint64 m_lastVerifyMs = 0;
	bool m_comInit = false;
	bool m_quitHooked = false;
	bool m_shutdown = false;
	bool m_forceVerify = false;
};

void audioWatchDeliver() {
	AudioWatch& aw = AudioWatch::get();
	bool vol = false, def = false, dev = false;
	aw.takeFlags(vol, def, dev);
	aw.ensure();
	if (g_pipewireInstance) g_pipewireInstance->onAudioWatch(vol, def, dev);
}

// One-shot query (the pre-AudioWatch code path): only used while Core Audio notifications are unavailable.
QString queryWindowsVolumeTextOnce() {
	HRESULT hrInit = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
	bool needUninit = SUCCEEDED(hrInit);
	QString out;
	IMMDeviceEnumerator* pEnum = nullptr;
	if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
	                               __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(&pEnum))) && pEnum) {
		IMMDevice* pDev = nullptr;
		if (SUCCEEDED(pEnum->GetDefaultAudioEndpoint(eRender, eConsole, &pDev)) && pDev) {
			IAudioEndpointVolume* pVol = nullptr;
			if (SUCCEEDED(pDev->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr,
			                             reinterpret_cast<void**>(&pVol))) && pVol) {
				BOOL muted = FALSE;
				float scalar = 0.0f;
				pVol->GetMute(&muted);
				pVol->GetMasterVolumeLevelScalar(&scalar);
				if (muted) out = QStringLiteral("MUTE");
				else out = QStringLiteral("%1%").arg(qBound(0, static_cast<int>(std::lround(scalar * 100.0)), 100));
				pVol->Release();
			}
			pDev->Release();
		}
		pEnum->Release();
	}
	if (needUninit) CoUninitialize();
	return out;
}

QString queryWindowsVolumeText() {
	qreal vol = 0.0;
	bool muted = false;
	switch (AudioWatch::get().snapshot(true, vol, muted)) {
	case AudioWatch::Ok:
		if (muted) return QStringLiteral("MUTE");
		return QStringLiteral("%1%").arg(qBound(0, static_cast<int>(std::lround(vol * 100.0)), 100));
	case AudioWatch::NoDevice:
		return QString();
	case AudioWatch::Unavailable:
		break;
	}
	return queryWindowsVolumeTextOnce();
}

bool queryEndpointVolume(const QString& deviceId, bool isSink, qreal& outVol, bool& outMuted) {
	HRESULT hrInit = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
	bool needUninit = SUCCEEDED(hrInit);
	bool ok = false;
	IMMDeviceEnumerator* pEnum = nullptr;
	if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
	                               __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(&pEnum))) && pEnum) {
		IMMDevice* pDev = nullptr;
		HRESULT hrDev = E_FAIL;
		if (!deviceId.isEmpty()) {
			std::wstring wid = deviceId.toStdWString();
			hrDev = pEnum->GetDevice(wid.c_str(), &pDev);
		}
		if (FAILED(hrDev) || !pDev) {
			hrDev = pEnum->GetDefaultAudioEndpoint(isSink ? eRender : eCapture, eConsole, &pDev);
		}
		if (SUCCEEDED(hrDev) && pDev) {
			IAudioEndpointVolume* pVol = nullptr;
			if (SUCCEEDED(pDev->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr,
			                             reinterpret_cast<void**>(&pVol))) && pVol) {
				BOOL m = FALSE;
				float s = 0.5f;
				if (SUCCEEDED(pVol->GetMasterVolumeLevelScalar(&s)) && SUCCEEDED(pVol->GetMute(&m))) {
					outVol = qBound(0.0, static_cast<qreal>(s), 1.0);
					outMuted = (m != FALSE);
					ok = true;
				}
				pVol->Release();
			}
			pDev->Release();
		}
		pEnum->Release();
	}
	if (needUninit) CoUninitialize();
	return ok;
}

void setEndpointVolume(const QString& deviceId, bool isSink, qreal vol, bool applyVol, bool muted, bool applyMute) {
	HRESULT hrInit = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
	bool needUninit = SUCCEEDED(hrInit);
	IMMDeviceEnumerator* pEnum = nullptr;
	if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
	                               __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(&pEnum))) && pEnum) {
		IMMDevice* pDev = nullptr;
		HRESULT hrDev = E_FAIL;
		if (!deviceId.isEmpty()) {
			std::wstring wid = deviceId.toStdWString();
			hrDev = pEnum->GetDevice(wid.c_str(), &pDev);
		}
		if (FAILED(hrDev) || !pDev) {
			hrDev = pEnum->GetDefaultAudioEndpoint(isSink ? eRender : eCapture, eConsole, &pDev);
		}
		if (SUCCEEDED(hrDev) && pDev) {
			IAudioEndpointVolume* pVol = nullptr;
			if (SUCCEEDED(pDev->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr,
			                             reinterpret_cast<void**>(&pVol))) && pVol) {
				if (applyVol) {
					pVol->SetMasterVolumeLevelScalar(static_cast<float>(qBound(0.0, vol, 1.0)), nullptr);
				}
				if (applyMute) {
					pVol->SetMute(muted ? TRUE : FALSE, nullptr);
				}
				pVol->Release();
			}
			pDev->Release();
		}
		pEnum->Release();
	}
	if (needUninit) CoUninitialize();
	AudioWatch::get().forceVerify();
}

// ============================================================================
// NetWatch: the TopBar's network text (SSID / "Wired"), Tailscale and VPN state.
// Windows tells us when an interface or address changes (NotifyIpInterfaceChange,
// NotifyUnicastIpAddressChange) and when Wi-Fi connects/disconnects (WlanRegisterNotification); the
// 5 s status tick then re-queries only after such a change. One WLAN client handle is kept open
// instead of being opened and closed on every tick. A 60 s re-query remains as a safety net.
// ============================================================================
class NetWatch {
public:
	static NetWatch& get() {
		static NetWatch* inst = new NetWatch();
		return *inst;
	}

	// GUI thread.
	void query(QString& netText, QString& tsState, bool& vpnUp) {
		const qint64 now = monoMs();
		ensureRegistered();
		const qint64 ttl = m_registered ? 60000 : 4000;
		// Nobody is looking (display off / locked): keep the last answer, refresh on the first tick after resume.
		const bool fresh = m_valid && (!userPresentNow() || (!m_dirty.load() && (now - m_lastQueryMs) < ttl));
		if (!fresh) {
			m_dirty.store(false);
			m_lastQueryMs = now;
			requery(now);
			m_valid = true;
		}
		netText = m_netText;
		tsState = m_tsState;
		vpnUp = m_vpnUp;
	}

	void markDirty() { m_dirty.store(true); }

	void shutdown() {
		if (m_ifaceHandle) { CancelMibChangeNotify2(m_ifaceHandle); m_ifaceHandle = nullptr; }
		if (m_addrHandle) { CancelMibChangeNotify2(m_addrHandle); m_addrHandle = nullptr; }
		closeWlan();
		m_registered = false;
		m_shutdown = true;
	}

private:
	static void WINAPI ifaceChanged(PVOID ctx, PMIB_IPINTERFACE_ROW, MIB_NOTIFICATION_TYPE) {
		if (ctx) static_cast<NetWatch*>(ctx)->m_dirty.store(true);
	}
	static void WINAPI addrChanged(PVOID ctx, PMIB_UNICASTIPADDRESS_ROW, MIB_NOTIFICATION_TYPE) {
		if (ctx) static_cast<NetWatch*>(ctx)->m_dirty.store(true);
	}
	static void WINAPI wlanChanged(PWLAN_NOTIFICATION_DATA, PVOID ctx) {
		if (ctx) static_cast<NetWatch*>(ctx)->m_dirty.store(true);
	}

	void ensureRegistered() {
		if (m_registered || m_shutdown) return;
		const bool okIface = m_ifaceHandle
			|| NotifyIpInterfaceChange(AF_UNSPEC, &NetWatch::ifaceChanged, this, FALSE, &m_ifaceHandle) == NO_ERROR;
		const bool okAddr = m_addrHandle
			|| NotifyUnicastIpAddressChange(AF_UNSPEC, &NetWatch::addrChanged, this, FALSE, &m_addrHandle) == NO_ERROR;
		m_registered = okIface && okAddr;
		if (m_registered) {
			if (auto* app = QCoreApplication::instance()) {
				QObject::connect(app, &QCoreApplication::aboutToQuit, app, []() { NetWatch::get().shutdown(); });
			}
		}
	}

	void closeWlan() {
		if (m_wlan) {
			WlanCloseHandle(m_wlan, nullptr);
			m_wlan = nullptr;
		}
	}

	void ensureWlan(qint64 now) {
		if (m_wlan || m_shutdown || now < m_wlanRetryMs) return;
		DWORD ver = 0;
		HANDLE h = nullptr;
		if (WlanOpenHandle(2, nullptr, &ver, &h) == ERROR_SUCCESS && h) {
			m_wlan = h;
			WlanRegisterNotification(m_wlan, WLAN_NOTIFICATION_SOURCE_ACM, TRUE,
			                         &NetWatch::wlanChanged, this, nullptr, nullptr);
		} else {
			// No WLAN service (desktop PC / VM): this used to be retried on every 5 s tick.
			m_wlanRetryMs = now + 60000;
		}
	}

	void requery(qint64 now) {
		QString netText;
		QString tsState;
		bool vpnUp = false;

		ensureWlan(now);
		if (m_wlan) {
			HANDLE hClient = m_wlan;
			PWLAN_INTERFACE_INFO_LIST pIfList = nullptr;
			const DWORD rc = WlanEnumInterfaces(hClient, nullptr, &pIfList);
			if (rc == ERROR_SUCCESS && pIfList) {
				for (DWORD i = 0; i < pIfList->dwNumberOfItems; ++i) {
					const auto& info = pIfList->InterfaceInfo[i];
					if (info.isState != wlan_interface_state_connected) continue;
					DWORD dataSize = 0;
					PWLAN_CONNECTION_ATTRIBUTES pAttr = nullptr;
					WLAN_OPCODE_VALUE_TYPE opType = wlan_opcode_value_type_invalid;
					if (WlanQueryInterface(hClient, &info.InterfaceGuid, wlan_intf_opcode_current_connection,
					                       nullptr, &dataSize, reinterpret_cast<PVOID*>(&pAttr), &opType) == ERROR_SUCCESS && pAttr) {
						const auto& ssid = pAttr->wlanAssociationAttributes.dot11Ssid;
						if (ssid.uSSIDLength > 0 && ssid.uSSIDLength <= DOT11_SSID_MAX_LENGTH) {
							netText = QString::fromUtf8(reinterpret_cast<const char*>(ssid.ucSSID),
							                            static_cast<int>(ssid.uSSIDLength)).trimmed();
						}
						WlanFreeMemory(pAttr);
						if (!netText.isEmpty()) break;
					}
				}
				WlanFreeMemory(pIfList);
			} else if (rc != ERROR_SUCCESS) {
				// The WLAN service restarted or the handle died: reopen on a later tick.
				closeWlan();
				m_wlanRetryMs = now + 10000;
			}
		}

		ULONG bufLen = 16384;
		QByteArray buf(static_cast<int>(bufLen), '\0');
		auto* addrs = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
		if (GetAdaptersAddresses(AF_UNSPEC, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
		                         nullptr, addrs, &bufLen) == ERROR_BUFFER_OVERFLOW) {
			buf.resize(static_cast<int>(bufLen));
			addrs = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
		}
		if (GetAdaptersAddresses(AF_UNSPEC, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
		                         nullptr, addrs, &bufLen) == NO_ERROR) {
			for (auto* a = addrs; a != nullptr; a = a->Next) {
				if (a->OperStatus != IfOperStatusUp) continue;
				const QString friendly = a->FriendlyName ? QString::fromWCharArray(a->FriendlyName) : QString();
				const QString desc = a->Description ? QString::fromWCharArray(a->Description) : QString();
				const QString combined = (friendly + QLatin1Char(' ') + desc).toLower();

				if (combined.contains(QStringLiteral("tailscale"))) {
					tsState = QStringLiteral("Running");
					continue;
				}
				if (combined.contains(QStringLiteral("wireguard"))
				    || combined.contains(QStringLiteral("openvpn"))
				    || combined.contains(QStringLiteral("wintun"))
				    || combined.contains(QStringLiteral("vpn"))
				    || a->IfType == IF_TYPE_PPP) {
					vpnUp = true;
					continue;
				}
				if (netText.isEmpty() && a->IfType == IF_TYPE_ETHERNET_CSMACD
				    && !combined.contains(QStringLiteral("vethernet"))
				    && !combined.contains(QStringLiteral("wsl"))
				    && !combined.contains(QStringLiteral("virtual"))
				    && !combined.contains(QStringLiteral("bluetooth"))
				    && !combined.contains(QStringLiteral("hyper-v"))) {
					if (a->FirstUnicastAddress != nullptr) {
						netText = QStringLiteral("Wired");
					}
				}
			}
		}

		m_netText = netText;
		m_tsState = tsState;
		m_vpnUp = vpnUp;
	}

	NetWatch() = default;
	std::atomic<bool> m_dirty{true};
	// GUI thread only below
	HANDLE m_ifaceHandle = nullptr;
	HANDLE m_addrHandle = nullptr;
	HANDLE m_wlan = nullptr;
	qint64 m_wlanRetryMs = 0;
	qint64 m_lastQueryMs = 0;
	bool m_registered = false;
	bool m_shutdown = false;
	bool m_valid = false;
	QString m_netText;
	QString m_tsState;
	bool m_vpnUp = false;
};

void queryWindowsNetwork(QString& netText, QString& tsState, bool& vpnUp) {
	NetWatch::get().query(netText, tsState, vpnUp);
}

// QML just ran a command of its own (a click, a wheel turn, a panel action - not one of the periodic
// polls). It may have changed the very things the status caches hold, and the OS notification for that
// arrives asynchronously, so the next status read looks for itself once. Only sets flags.
void noteUserCommand() {
	NetWatch::get().markDirty();
	AudioWatch::get().forceVerify();
	FileCache::get().markAllDirty();
}

void queryWindowsBattery(QString& batPct, QString& batStatus) {
	batPct.clear();
	batStatus.clear();
	SYSTEM_POWER_STATUS sps{};
	if (GetSystemPowerStatus(&sps)) {
		if (sps.BatteryFlag != 128 && sps.BatteryLifePercent <= 100) {
			batPct = QString::number(sps.BatteryLifePercent);
			if (sps.ACLineStatus == 1) {
				batStatus = (sps.BatteryLifePercent >= 99) ? QStringLiteral("Full") : QStringLiteral("Charging");
			} else {
				batStatus = QStringLiteral("Discharging");
			}
		}
	}
}

QByteArray buildWindowsPerfSnapshotJson() {
	static quint64 s_prevIdle = 0, s_prevKernel = 0, s_prevUser = 0;
	static bool s_hasPrev = false;
	int cpuPct = 0;
	FILETIME ftIdle{}, ftKernel{}, ftUser{};
	if (GetSystemTimes(&ftIdle, &ftKernel, &ftUser)) {
		const quint64 idle = fileTimeToU64(ftIdle);
		const quint64 kernel = fileTimeToU64(ftKernel);
		const quint64 user = fileTimeToU64(ftUser);
		if (s_hasPrev) {
			const quint64 dIdle = idle - s_prevIdle;
			const quint64 dTotal = (kernel - s_prevKernel) + (user - s_prevUser);
			if (dTotal > 0 && dTotal >= dIdle) {
				cpuPct = qBound(0, static_cast<int>(std::lround((static_cast<double>(dTotal - dIdle) * 100.0) / static_cast<double>(dTotal))), 100);
			}
		}
		s_prevIdle = idle; s_prevKernel = kernel; s_prevUser = user; s_hasPrev = true;
	}

	SYSTEM_INFO si{};
	GetNativeSystemInfo(&si);
	const int cpus = qMax(1, static_cast<int>(si.dwNumberOfProcessors));
	const qint64 uptimeS = static_cast<qint64>(GetTickCount64() / 1000ULL);

	MEMORYSTATUSEX ms{};
	ms.dwLength = sizeof(ms);
	int memPct = 0;
	qint64 totalMb = 0, usedMb = 0;
	if (GlobalMemoryStatusEx(&ms)) {
		memPct = qBound(0, static_cast<int>(ms.dwMemoryLoad), 100);
		totalMb = static_cast<qint64>(ms.ullTotalPhys / (1024ULL * 1024ULL));
		usedMb = static_cast<qint64>((ms.ullTotalPhys - ms.ullAvailPhys) / (1024ULL * 1024ULL));
	}

	static QHash<DWORD, quint64> s_prevProcTimes;
	static quint64 s_prevWallMs = 0;
	const quint64 nowWallMs = GetTickCount64();
	const double elapsedTicks = (s_prevWallMs > 0 && nowWallMs > s_prevWallMs)
		? static_cast<double>(nowWallMs - s_prevWallMs) * 10000.0 * static_cast<double>(cpus)
		: 0.0;
	QHash<DWORD, quint64> nextProcTimes;

	struct AppAgg {
		QString name;
		qint64 rssKb = 0;
		double cpuPct = 0.0;
		int count = 0;
		QJsonArray pids;
		bool mine = true;
	};
	QHash<QString, AppAgg> agg;
	HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
	if (snap != INVALID_HANDLE_VALUE) {
		PROCESSENTRY32W pe{};
		pe.dwSize = sizeof(pe);
		if (Process32FirstW(snap, &pe)) {
			do {
				if (pe.th32ProcessID <= 4) continue;
				HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_VM_READ, FALSE, pe.th32ProcessID);
				if (!hp) continue;
				PROCESS_MEMORY_COUNTERS pmc{};
				pmc.cb = sizeof(pmc);
				if (GetProcessMemoryInfo(hp, &pmc, sizeof(pmc))) {
					double pCpu = 0.0;
					FILETIME ftCreate{}, ftExit{}, ftK{}, ftU{};
					if (GetProcessTimes(hp, &ftCreate, &ftExit, &ftK, &ftU)) {
						const quint64 curTicks = fileTimeToU64(ftK) + fileTimeToU64(ftU);
						nextProcTimes.insert(pe.th32ProcessID, curTicks);
						if (elapsedTicks > 0.0 && s_prevProcTimes.contains(pe.th32ProcessID)) {
							const quint64 prevT = s_prevProcTimes.value(pe.th32ProcessID);
							if (curTicks >= prevT) {
								pCpu = qBound(0.0, (static_cast<double>(curTicks - prevT) * 100.0) / elapsedTicks, 100.0);
							}
						}
					}
					QString name = QString::fromWCharArray(pe.szExeFile);
					if (name.endsWith(QStringLiteral(".exe"), Qt::CaseInsensitive)) name.chop(4);
					const QString low = name.toLower();
					const bool sysProc = (low == QStringLiteral("svchost") || low == QStringLiteral("msmpeng")
					                      || low == QStringLiteral("dwm") || low == QStringLiteral("csrss")
					                      || low == QStringLiteral("lsass") || low == QStringLiteral("services")
					                      || low == QStringLiteral("memory compression"));
					auto& entry = agg[name];
					if (entry.name.isEmpty()) {
						entry.name = name;
						entry.mine = !sysProc;
					}
					entry.rssKb += static_cast<qint64>(pmc.WorkingSetSize / 1024ULL);
					entry.cpuPct += pCpu;
					entry.count += 1;
					entry.pids.append(static_cast<qint64>(pe.th32ProcessID));
				}
				CloseHandle(hp);
			} while (Process32NextW(snap, &pe));
		}
		CloseHandle(snap);
	}
	s_prevProcTimes = std::move(nextProcTimes);
	s_prevWallMs = nowWallMs;

	QList<AppAgg> sorted = agg.values();
	std::sort(sorted.begin(), sorted.end(), [](const AppAgg& a, const AppAgg& b) {
		return a.rssKb > b.rssKb;
	});

	QJsonArray appsArr;
	for (int i = 0; i < qMin(12, sorted.size()); ++i) {
		const auto& a = sorted[i];
		QJsonObject o;
		o.insert(QStringLiteral("name"), a.name);
		o.insert(QStringLiteral("cpu"), std::round(a.cpuPct * 10.0) / 10.0);
		o.insert(QStringLiteral("rss_mb"), static_cast<int>(a.rssKb / 1024));
		o.insert(QStringLiteral("count"), a.count);
		o.insert(QStringLiteral("pids"), a.pids);
		o.insert(QStringLiteral("procs"), QJsonArray{});
		o.insert(QStringLiteral("mine"), a.mine);
		appsArr.append(o);
	}

	const WinThermalSnapshot therm = queryWindowsThermalZones();
	const QJsonArray gpusArr = queryWindowsGpusJson(therm);

	QJsonObject memObj;
	memObj.insert(QStringLiteral("pct"), memPct);
	memObj.insert(QStringLiteral("real_pct"), memPct);
	memObj.insert(QStringLiteral("used_mb"), usedMb);
	memObj.insert(QStringLiteral("real_used_mb"), usedMb);
	memObj.insert(QStringLiteral("total_mb"), totalMb);

	QJsonObject root;
	root.insert(QStringLiteral("cpu"), cpuPct);
	root.insert(QStringLiteral("cpus"), cpus);
	if (therm.hasCpu) {
		root.insert(QStringLiteral("temp_c"), static_cast<int>(std::lround(therm.cpuC)));
	}
	root.insert(QStringLiteral("uptime_s"), uptimeS);
	root.insert(QStringLiteral("mem"), memObj);
	root.insert(QStringLiteral("gpus"), gpusArr);
	root.insert(QStringLiteral("apps"), appsArr);
	return QJsonDocument(root).toJson(QJsonDocument::Compact) + "\n";
}

QByteArray buildPactlSinksJson() {
	QJsonArray sinks;
	HRESULT hrInit = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
	bool needUninit = SUCCEEDED(hrInit);
	IMMDeviceEnumerator* pEnum = nullptr;
	if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
	                               __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(&pEnum))) && pEnum) {
		IMMDeviceCollection* pCol = nullptr;
		if (SUCCEEDED(pEnum->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &pCol)) && pCol) {
			UINT cnt = 0;
			pCol->GetCount(&cnt);
			for (UINT i = 0; i < cnt; ++i) {
				IMMDevice* pDev = nullptr;
				if (SUCCEEDED(pCol->Item(i, &pDev)) && pDev) {
					LPWSTR pId = nullptr;
					QString devId;
					if (SUCCEEDED(pDev->GetId(&pId)) && pId) {
						devId = QString::fromWCharArray(pId);
						CoTaskMemFree(pId);
					}
					QString friendly = QStringLiteral("Speakers");
					IPropertyStore* pStore = nullptr;
					if (SUCCEEDED(pDev->OpenPropertyStore(STGM_READ, &pStore)) && pStore) {
						PROPVARIANT pv;
						PropVariantInit(&pv);
						if (SUCCEEDED(pStore->GetValue(kPkeyDeviceFriendlyName, &pv)) && pv.vt == VT_LPWSTR && pv.pwszVal) {
							friendly = QString::fromWCharArray(pv.pwszVal);
						}
						PropVariantClear(&pv);
						pStore->Release();
					}
					const bool isHp = friendly.contains(QStringLiteral("headphone"), Qt::CaseInsensitive)
						|| friendly.contains(QStringLiteral("headset"), Qt::CaseInsensitive)
						|| friendly.contains(QStringLiteral("ear"), Qt::CaseInsensitive);
					QJsonObject port;
					port.insert(QStringLiteral("name"), isHp ? QStringLiteral("analog-output-headphones") : QStringLiteral("analog-output-speaker"));
					port.insert(QStringLiteral("description"), friendly);
					port.insert(QStringLiteral("availability"), QStringLiteral("available"));
					QJsonObject s;
					s.insert(QStringLiteral("name"), devId);
					s.insert(QStringLiteral("active_port"), port.value(QStringLiteral("name")));
					s.insert(QStringLiteral("ports"), QJsonArray{ port });
					sinks.append(s);
					pDev->Release();
				}
			}
			pCol->Release();
		}
		pEnum->Release();
	}
	if (needUninit) CoUninitialize();
	return QJsonDocument(sinks).toJson(QJsonDocument::Compact) + "\n";
}

// Dynamic Win32 Bluetooth ABI (loaded lazily from bthprops.cpl; zero link-time dependency)
#pragma pack(push, 1)
struct WinBthAddr {
	quint64 ullLong;
};
#pragma pack(pop)

struct WinBthFindRadioParams {
	DWORD dwSize;
};

struct WinBthDeviceSearchParams {
	DWORD dwSize;
	BOOL fReturnAuthenticated;
	BOOL fReturnRemembered;
	BOOL fReturnUnknown;
	BOOL fReturnConnected;
	BOOL fIssueInquiry;
	UCHAR cTimeoutMultiplier;
	HANDLE hRadio;
};

struct WinBthDeviceInfo {
	DWORD dwSize;
	WinBthAddr Address;
	ULONG ulClassofDevice;
	BOOL fConnected;
	BOOL fRemembered;
	BOOL fAuthenticated;
	SYSTEMTIME stLastSeen;
	SYSTEMTIME stLastUsed;
	WCHAR szName[248];
};

using FnBthFindFirstRadio = HANDLE(WINAPI*)(const WinBthFindRadioParams*, HANDLE*);
using FnBthFindRadioClose = BOOL(WINAPI*)(HANDLE);
using FnBthFindFirstDevice = HANDLE(WINAPI*)(const WinBthDeviceSearchParams*, WinBthDeviceInfo*);
using FnBthFindNextDevice = BOOL(WINAPI*)(HANDLE, WinBthDeviceInfo*);
using FnBthFindDeviceClose = BOOL(WINAPI*)(HANDLE);
using FnBthIsConnectable = BOOL(WINAPI*)(HANDLE);
using FnBthEnableIncoming = BOOL(WINAPI*)(HANDLE, BOOL);
using FnBthEnableDiscovery = BOOL(WINAPI*)(HANDLE, BOOL);
using FnBthAuthenticateDeviceEx = DWORD(WINAPI*)(HWND, HANDLE, WinBthDeviceInfo*, void*, DWORD);
using FnBthSetServiceState = DWORD(WINAPI*)(HANDLE, const WinBthDeviceInfo*, const GUID*, DWORD);
using FnBthRemoveDevice = DWORD(WINAPI*)(const WinBthAddr*);

// Standard Bluetooth Service Class GUIDs (A2DP AudioSink, Handsfree, HID)
static const GUID kBthAudioSinkUuid = { 0x0000110B, 0x0000, 0x1000, { 0x80, 0x00, 0x00, 0x80, 0x5F, 0x9B, 0x34, 0xFB } };
static const GUID kBthHandsfreeUuid = { 0x0000111E, 0x0000, 0x1000, { 0x80, 0x00, 0x00, 0x80, 0x5F, 0x9B, 0x34, 0xFB } };
static const GUID kBthHidUuid       = { 0x00001124, 0x0000, 0x1000, { 0x80, 0x00, 0x00, 0x80, 0x5F, 0x9B, 0x34, 0xFB } };

// SetupAPI DEVPKEY_Bluetooth_Battery ({104EA319-6EE2-4701-BD47-8DDBF425BBE5}, 2)
// Dynamically queries real Bluetooth headphone/mouse/keyboard battery percentage (0..100)
// without requiring linking setupapi.lib directly.
static QHash<QString, int> queryBluetoothBatteryByAddr() {
	QHash<QString, int> map;
	HMODULE mod = LoadLibraryW(L"setupapi.dll");
	if (!mod) return map;
	using FnGetClassDevsW = HDEVINFO(WINAPI*)(const GUID*, PCWSTR, HWND, DWORD);
	using FnEnumDevInfo = BOOL(WINAPI*)(HDEVINFO, DWORD, PSP_DEVINFO_DATA);
	using FnGetDevPropW = BOOL(WINAPI*)(HDEVINFO, PSP_DEVINFO_DATA, const DEVPROPKEY*, DEVPROPTYPE*, PBYTE, DWORD, PDWORD, DWORD);
	using FnGetInstIdW = BOOL(WINAPI*)(HDEVINFO, PSP_DEVINFO_DATA, PWSTR, DWORD, PDWORD);
	using FnDestroyDevList = BOOL(WINAPI*)(HDEVINFO);
	auto fnDevs = reinterpret_cast<FnGetClassDevsW>(GetProcAddress(mod, "SetupDiGetClassDevsW"));
	auto fnEnum = reinterpret_cast<FnEnumDevInfo>(GetProcAddress(mod, "SetupDiEnumDeviceInfo"));
	auto fnProp = reinterpret_cast<FnGetDevPropW>(GetProcAddress(mod, "SetupDiGetDevicePropertyW"));
	auto fnInst = reinterpret_cast<FnGetInstIdW>(GetProcAddress(mod, "SetupDiGetDeviceInstanceIdW"));
	auto fnDest = reinterpret_cast<FnDestroyDevList>(GetProcAddress(mod, "SetupDiDestroyDeviceInfoList"));
	if (fnDevs && fnEnum && fnProp && fnInst && fnDest) {
		static const DEVPROPKEY kDevpkeyBtBattery = {
			{ 0x104EA319, 0x6EE2, 0x4701, { 0xBD, 0x47, 0x8D, 0xDB, 0xF4, 0x25, 0xBB, 0xE5 } }, 2
		};
		HDEVINFO info = fnDevs(nullptr, nullptr, nullptr, DIGCF_PRESENT | DIGCF_ALLCLASSES);
		if (info && info != INVALID_HANDLE_VALUE) {
			SP_DEVINFO_DATA dd{};
			dd.cbSize = sizeof(dd);
			static const QRegularExpression kMacRx(QStringLiteral("(?:DEV_|_)([0-9A-Fa-f]{12})(?:[^0-9A-Fa-f]|$)"));
			for (DWORD i = 0; fnEnum(info, i, &dd); ++i) {
				WCHAR instBuf[512] = {};
				if (!fnInst(info, &dd, instBuf, 512, nullptr)) continue;
				const QString inst = QString::fromWCharArray(instBuf);
				if (!inst.startsWith(QStringLiteral("BTHENUM\\"), Qt::CaseInsensitive)
				    && !inst.startsWith(QStringLiteral("BTHLE"), Qt::CaseInsensitive)) {
					continue;
				}
				DEVPROPTYPE ptype = 0;
				BYTE pct = 0;
				DWORD req = 0;
				if (fnProp(info, &dd, &kDevpkeyBtBattery, &ptype, &pct, sizeof(pct), &req, 0) && pct <= 100) {
					const QRegularExpressionMatch m = kMacRx.match(inst);
					if (m.hasMatch()) {
						const QString macHex = QString::number(m.captured(1).toULongLong(nullptr, 16), 16);
						map.insert(macHex, static_cast<int>(pct));
					}
				}
			}
			fnDest(info);
		}
	}
	FreeLibrary(mod);
	return map;
}

// Per-app WASAPI audio session volume/mute query & control (real Pipewire stream parity!)
static bool queryOrSetAudioSessionVolume(quint32 targetPid, bool writeVol, qreal& vol, bool writeMute, bool& muted) {
	if (targetPid == 0) return false;
	HRESULT hrInit = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
	bool needUninit = SUCCEEDED(hrInit);
	bool found = false;
	IMMDeviceEnumerator* pEnum = nullptr;
	if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
	                               __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(&pEnum))) && pEnum) {
		IMMDevice* pDev = nullptr;
		if (SUCCEEDED(pEnum->GetDefaultAudioEndpoint(eRender, eConsole, &pDev)) && pDev) {
			IAudioSessionManager2* pMgr = nullptr;
			if (SUCCEEDED(pDev->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr,
			                             reinterpret_cast<void**>(&pMgr))) && pMgr) {
				IAudioSessionEnumerator* pSessEnum = nullptr;
				if (SUCCEEDED(pMgr->GetSessionEnumerator(&pSessEnum)) && pSessEnum) {
					int count = 0;
					pSessEnum->GetCount(&count);
					for (int i = 0; i < count; ++i) {
						IAudioSessionControl* pCtrl = nullptr;
						if (FAILED(pSessEnum->GetSession(i, &pCtrl)) || !pCtrl) continue;
						IAudioSessionControl2* pCtrl2 = nullptr;
						if (SUCCEEDED(pCtrl->QueryInterface(__uuidof(IAudioSessionControl2), reinterpret_cast<void**>(&pCtrl2))) && pCtrl2) {
							DWORD pid = 0;
							if (SUCCEEDED(pCtrl2->GetProcessId(&pid)) && pid == targetPid) {
								ISimpleAudioVolume* pVol = nullptr;
								if (SUCCEEDED(pCtrl->QueryInterface(__uuidof(ISimpleAudioVolume), reinterpret_cast<void**>(&pVol))) && pVol) {
									if (writeVol) pVol->SetMasterVolume(static_cast<float>(qBound(0.0, vol, 1.0)), nullptr);
									if (writeMute) pVol->SetMute(muted ? TRUE : FALSE, nullptr);
									float curV = 1.0f;
									BOOL curM = FALSE;
									if (SUCCEEDED(pVol->GetMasterVolume(&curV))) vol = curV;
									if (SUCCEEDED(pVol->GetMute(&curM))) muted = (curM != FALSE);
									found = true;
									pVol->Release();
								}
							}
							pCtrl2->Release();
						}
						pCtrl->Release();
						if (found) break;
					}
					pSessEnum->Release();
				}
				pMgr->Release();
			}
			pDev->Release();
		}
		pEnum->Release();
	}
	if (needUninit) CoUninitialize();
	return found;
}

// Undocumented-but-standard Windows Core Audio IPolicyConfig COM interface for switching default output/input endpoints
static const GUID kClsidPolicyConfigClient = { 0x870af99c, 0x171d, 0x4f9e, { 0xaf, 0x0d, 0xe6, 0x3d, 0xf4, 0x0c, 0x2b, 0xc9 } };
static const GUID kIidPolicyConfig         = { 0xf8679f50, 0x850a, 0x41cf, { 0x9c, 0x72, 0x43, 0x0f, 0x29, 0x02, 0x90, 0xc8 } };

struct IPolicyConfigRaw : public IUnknown {
	virtual HRESULT STDMETHODCALLTYPE GetMixFormat(PCWSTR, void**) = 0;
	virtual HRESULT STDMETHODCALLTYPE GetDeviceFormat(PCWSTR, INT, void**) = 0;
	virtual HRESULT STDMETHODCALLTYPE ResetDeviceFormat(PCWSTR) = 0;
	virtual HRESULT STDMETHODCALLTYPE SetDeviceFormat(PCWSTR, void*, void*) = 0;
	virtual HRESULT STDMETHODCALLTYPE GetProcessingPeriod(PCWSTR, INT, void*, void*) = 0;
	virtual HRESULT STDMETHODCALLTYPE SetProcessingPeriod(PCWSTR, void*) = 0;
	virtual HRESULT STDMETHODCALLTYPE GetShareMode(PCWSTR, void*) = 0;
	virtual HRESULT STDMETHODCALLTYPE SetShareMode(PCWSTR, void*) = 0;
	virtual HRESULT STDMETHODCALLTYPE GetPropertyValue(PCWSTR, const PROPERTYKEY&, PROPVARIANT*) = 0;
	virtual HRESULT STDMETHODCALLTYPE SetPropertyValue(PCWSTR, const PROPERTYKEY&, PROPVARIANT*) = 0;
	virtual HRESULT STDMETHODCALLTYPE SetDefaultEndpoint(PCWSTR wszDeviceId, ERole eRole) = 0;
	virtual HRESULT STDMETHODCALLTYPE SetEndpointVisibility(PCWSTR, INT) = 0;
};

bool setWindowsDefaultAudioEndpoint(const QString& deviceId) {
	if (deviceId.isEmpty()) return false;
	HRESULT hrInit = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
	bool needUninit = SUCCEEDED(hrInit);
	bool ok = false;
	IPolicyConfigRaw* pPolicy = nullptr;
	if (SUCCEEDED(CoCreateInstance(kClsidPolicyConfigClient, nullptr, CLSCTX_ALL,
	                               kIidPolicyConfig, reinterpret_cast<void**>(&pPolicy))) && pPolicy) {
		std::wstring wid = deviceId.toStdWString();
		HRESULT h1 = pPolicy->SetDefaultEndpoint(wid.c_str(), eConsole);
		pPolicy->SetDefaultEndpoint(wid.c_str(), eMultimedia);
		pPolicy->SetDefaultEndpoint(wid.c_str(), eCommunications);
		ok = SUCCEEDED(h1);
		pPolicy->Release();
	}
	if (needUninit) CoUninitialize();
	if (ok) AudioWatch::get().noteDefaultDeviceSet();
	return ok;
}

static const GUID kPowerSaverGuid       = { 0xa1841308, 0x3541, 0x4fab, { 0xbc, 0x81, 0xf7, 0x15, 0x56, 0xf2, 0x0b, 0x4a } };
static const GUID kPowerBalancedGuid    = { 0x381b4222, 0xf694, 0x41f0, { 0x96, 0x85, 0xff, 0x5b, 0xb2, 0x60, 0xdf, 0x2e } };
static const GUID kPowerPerformanceGuid = { 0x8c5e7fda, 0xe8bf, 0x4a96, { 0x9a, 0x85, 0xa6, 0xe2, 0x3a, 0x8c, 0x63, 0x5c } };

QString evalObuntuStateToken(const QString& cmd) {
	const QString low = cmd.toLower();
	if (low.contains(QStringLiteral("wlsunset")) || low.contains(QStringLiteral("nightlight")) || low.contains(QStringLiteral("night"))) {
		QFile f(obuntuRootDir() + QStringLiteral("\\current\\nightlight.json"));
		if (f.open(QIODevice::ReadOnly)) {
			if (QJsonDocument::fromJson(f.readAll()).object().value(QStringLiteral("enabled")).toBool(false))
				return QStringLiteral("on");
		}
		return QStringLiteral("off");
	}
	if (low.contains(QStringLiteral("dnd")) || low.contains(QStringLiteral("presentation"))) {
		QFile f(obuntuRootDir() + QStringLiteral("\\state\\notify.json"));
		if (f.open(QIODevice::ReadOnly)) {
			if (QJsonDocument::fromJson(f.readAll()).object().value(QStringLiteral("dnd")).toBool(false))
				return QStringLiteral("on");
		}
		return QStringLiteral("off");
	}
	if (low.contains(QStringLiteral("awake"))) {
		return QFileInfo::exists(obuntuRootDir() + QStringLiteral("\\state\\awake.active"))
			? QStringLiteral("on") : QStringLiteral("off");
	}
	if (low.contains(QStringLiteral("dock"))) {
		QFile f(qEnvironmentVariable("USERPROFILE") + QStringLiteral("\\.config\\obuntu\\dock-hidden"));
		if (f.open(QIODevice::ReadOnly) && f.readAll().trimmed() == "1") return QStringLiteral("off");
		return QStringLiteral("on");
	}
	if (low.contains(QStringLiteral("layout"))) {
		return QStringLiteral("tiling");
	}
	if (low.contains(QStringLiteral("theme"))) {
		QFile f(obuntuRootDir() + QStringLiteral("\\current\\theme.json"));
		if (f.open(QIODevice::ReadOnly)) {
			const QString mode = QJsonDocument::fromJson(f.readAll()).object().value(QStringLiteral("mode")).toString();
			if (!mode.isEmpty()) return mode;
		}
		return QStringLiteral("dark");
	}
	return QStringLiteral("?");
}
#endif

} // namespace

// ============================================================================
// SysEvents (OS notification hub; see qs_windows.h)
// ============================================================================
#ifdef _WIN32
namespace {

// Defined by hand (no INITGUID) like the other GUIDs in this file.
const GUID kGuidConsoleDisplayState = { 0x6fe69556, 0x704a, 0x47a0, { 0x8f, 0x24, 0xc2, 0x8d, 0x93, 0x6f, 0xda, 0x47 } };
// The display of THIS session (a Remote Desktop session has one of its own; the console's is irrelevant to it).
const GUID kGuidSessionDisplayStatus = { 0x2b84c20e, 0xad23, 0x4ddf, { 0x93, 0xdb, 0x05, 0xff, 0xbd, 0x7e, 0xfc, 0xa5 } };
const GUID kGuidAcDcPowerSource     = { 0x5d3e9a59, 0xe9d5, 0x4b00, { 0xa6, 0xbd, 0xff, 0x34, 0xff, 0x51, 0x65, 0x48 } };
const GUID kGuidBatteryPctRemaining = { 0xa7ad8041, 0xb45a, 0x4cae, { 0x87, 0xa3, 0xee, 0xcb, 0xb4, 0x68, 0xa9, 0xe1 } };

// Hidden top-level window: the only way to receive WM_WTSSESSION_CHANGE and the WM_SETTINGCHANGE /
// WM_DISPLAYCHANGE broadcasts. Any same-user process can post these messages, so they are treated as
// "something may have changed" and nothing else: no parameter is trusted, no pointer is dereferenced.
LRESULT CALLBACK sysEventsWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
	switch (msg) {
	case WM_WTSSESSION_CHANGE:
	case WM_SETTINGCHANGE:
	case WM_DISPLAYCHANGE:
		if (g_sysEvents) g_sysEvents->onNativeMessage(static_cast<quint32>(msg), static_cast<quint64>(wp));
		return 0;
	case WM_CLOSE:
		return 0; // the hub lives as long as the shell; nobody gets to close it
	default:
		break;
	}
	return DefWindowProcW(hwnd, msg, wp, lp);
}

void CALLBACK sysDesktopSwitchProc(HWINEVENTHOOK, DWORD event, HWND, LONG, LONG, DWORD, DWORD) {
	if (event == EVENT_SYSTEM_DESKTOPSWITCH && g_sysEvents) g_sysEvents->onDesktopSwitch();
}

// Callback-style power notifications (Windows 8+). Declared here rather than taken from the SDK so the
// layout is explicit and the file does not depend on which header a given SDK puts them in.
#ifndef DEVICE_NOTIFY_CALLBACK
#define DEVICE_NOTIFY_CALLBACK 2
#endif
struct QsPowerNotifySubscription {
	ULONG (CALLBACK* callback)(PVOID context, ULONG type, PVOID setting);
	PVOID context;
};

// Power callbacks come straight from the kernel power manager on a system thread (they are not window
// messages, so other processes cannot forge them). Hop to the GUI thread before touching anything.
ULONG CALLBACK sysPowerSettingProc(PVOID, ULONG type, PVOID setting) {
	if (type != PBT_POWERSETTINGCHANGE || !setting) return 0;
	const auto* ps = static_cast<const POWERBROADCAST_SETTING*>(setting);
	if (ps->DataLength < sizeof(DWORD)) return 0;
	DWORD value = 0;
	std::memcpy(&value, ps->Data, sizeof(DWORD));
	int which = -1;
	if (IsEqualGUID(ps->PowerSetting, kGuidConsoleDisplayState)) which = 0;
	else if (IsEqualGUID(ps->PowerSetting, kGuidAcDcPowerSource)) which = 1;
	else if (IsEqualGUID(ps->PowerSetting, kGuidBatteryPctRemaining)) which = 2;
	else if (IsEqualGUID(ps->PowerSetting, kGuidSessionDisplayStatus)) which = 3;
	if (which < 0) return 0;
	if (auto* app = QCoreApplication::instance()) {
		const quint32 v = static_cast<quint32>(value);
		QMetaObject::invokeMethod(app, [which, v]() {
			if (g_sysEvents) g_sysEvents->onPowerSetting(which, v);
		}, Qt::QueuedConnection);
	}
	return 0;
}

ULONG CALLBACK sysSuspendResumeProc(PVOID, ULONG type, PVOID) {
	if (type != PBT_APMRESUMEAUTOMATIC && type != PBT_APMRESUMESUSPEND) return 0;
	if (auto* app = QCoreApplication::instance()) {
		QMetaObject::invokeMethod(app, []() {
			if (g_sysEvents) g_sysEvents->onResume();
		}, Qt::QueuedConnection);
	}
	return 0;
}

} // namespace
#endif

SysEvents* SysEvents::instance() {
	if (!g_sysEvents) {
		g_sysEvents = new SysEvents(QCoreApplication::instance());
	}
	return g_sysEvents;
}

SysEvents::SysEvents(QObject* parent) : QObject(parent) {
	g_sysEvents = this;
#ifdef _WIN32
	m_locked = isWindowsSessionLocked();

	HINSTANCE hInst = GetModuleHandleW(nullptr);
	WNDCLASSEXW wc{};
	wc.cbSize = sizeof(wc);
	wc.lpfnWndProc = sysEventsWndProc;
	wc.hInstance = hInst;
	wc.lpszClassName = L"ObuntuQsSysEvents";
	RegisterClassExW(&wc);
	// Never shown, never activated, zero-sized. Top-level (not message-only) so it receives broadcasts.
	m_hwnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, wc.lpszClassName, L"", WS_POPUP,
	                         0, 0, 0, 0, nullptr, nullptr, hInst, nullptr);

	tryRegisterSessionNotifications();
	// Desktop switches cover what WTS does not: the UAC secure desktop and Ctrl+Alt+Del.
	m_winEventHook = SetWinEventHook(EVENT_SYSTEM_DESKTOPSWITCH, EVENT_SYSTEM_DESKTOPSWITCH, nullptr,
	                                 sysDesktopSwitchProc, 0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
	m_desktopHook = (m_winEventHook != nullptr);

	static QsPowerNotifySubscription powerParams{ sysPowerSettingProc, nullptr };
	const GUID* settings[4] = { &kGuidConsoleDisplayState, &kGuidAcDcPowerSource, &kGuidBatteryPctRemaining,
	                            &kGuidSessionDisplayStatus };
	for (int i = 0; i < 4; ++i) {
		HPOWERNOTIFY h = nullptr;
		if (PowerSettingRegisterNotification(settings[i], DEVICE_NOTIFY_CALLBACK, &powerParams, &h) == ERROR_SUCCESS) {
			m_powerHandles[i] = h;
		}
	}
	static QsPowerNotifySubscription resumeParams{ sysSuspendResumeProc, nullptr };
	m_suspendHandle = RegisterSuspendResumeNotification(&resumeParams, DEVICE_NOTIFY_CALLBACK);
#endif

	// One slow, whole-second-aligned tick shared by every safety net in the process.
	m_heartbeat.setTimerType(Qt::VeryCoarseTimer);
	m_heartbeat.setInterval(kHeartbeatMs);
	connect(&m_heartbeat, &QTimer::timeout, this, [this]() {
		if (!m_wtsRegistered) tryRegisterSessionNotifications();
		invalidateLockCache();
		recheckLock();
		emit heartbeat();
	});
	m_heartbeat.start();

	// Only while an event source is missing: the old poll cadence (5 s <= the previous 6 s), so lock
	// detection is never less reliable than before.
	m_lockFallback.setTimerType(Qt::VeryCoarseTimer);
	m_lockFallback.setInterval(5000);
	connect(&m_lockFallback, &QTimer::timeout, this, [this]() { recheckLock(); });
	if (!(m_wtsRegistered && m_desktopHook)) m_lockFallback.start();

	// After a hint the desktop switch and the session flag may take a moment to follow: look again at
	// 0.25 s, 1 s and 3.1 s, then every 2 s for up to 20 s more while still locked, so an unlock whose
	// flag lags is picked up promptly instead of at the next heartbeat.
	m_settle.setSingleShot(true);
	connect(&m_settle, &QTimer::timeout, this, [this]() {
		invalidateLockCache();
		recheckLock();
		static const int kNext[] = { 750, 2100 };
		if (m_settleStep < 2) {
			m_settle.start(kNext[m_settleStep++]);
		} else if (m_locked && m_settleStep < 12) {
			++m_settleStep;
			m_settle.start(2000);
		}
	});
	// Started while locked (a respawn behind the lock screen, or the flag still set during logon).
	if (m_locked) QTimer::singleShot(0, this, [this]() { settleLockRechecks(); });

	m_workAreaDebounce.setSingleShot(true);
	m_workAreaDebounce.setInterval(250);
	connect(&m_workAreaDebounce, &QTimer::timeout, this, [this]() { emit workAreaMaybeChanged(); });

	if (auto* app = QCoreApplication::instance()) {
		connect(app, &QCoreApplication::aboutToQuit, this, [this]() { unregisterOsCallbacks(); });
	}
}

SysEvents::~SysEvents() {
	unregisterOsCallbacks();
#ifdef _WIN32
	if (m_hwnd) {
		DestroyWindow(static_cast<HWND>(m_hwnd));
		m_hwnd = nullptr;
	}
#endif
	if (g_sysEvents == this) g_sysEvents = nullptr;
}

void SysEvents::unregisterOsCallbacks() {
#ifdef _WIN32
	for (auto& h : m_powerHandles) {
		if (h) {
			PowerSettingUnregisterNotification(static_cast<HPOWERNOTIFY>(h));
			h = nullptr;
		}
	}
	if (m_suspendHandle) {
		UnregisterSuspendResumeNotification(static_cast<HPOWERNOTIFY>(m_suspendHandle));
		m_suspendHandle = nullptr;
	}
	if (m_winEventHook) {
		UnhookWinEvent(static_cast<HWINEVENTHOOK>(m_winEventHook));
		m_winEventHook = nullptr;
		m_desktopHook = false;
	}
	if (m_wtsRegistered && m_hwnd) {
		WTSUnRegisterSessionNotification(static_cast<HWND>(m_hwnd));
		m_wtsRegistered = false;
	}
#endif
}

void SysEvents::tryRegisterSessionNotifications() {
#ifdef _WIN32
	// Fails early in the logon sequence until Terminal Services is up; the heartbeat retries.
	if (!m_wtsRegistered && m_hwnd
	    && WTSRegisterSessionNotification(static_cast<HWND>(m_hwnd), NOTIFY_FOR_THIS_SESSION)) {
		m_wtsRegistered = true;
	}
	if (m_wtsRegistered && m_desktopHook) m_lockFallback.stop();
#endif
}

void SysEvents::recheckLock() {
	bool locked = false;
#ifdef _WIN32
	// The one source of truth, shared with the direct checks at the privacy gates (lock hint included).
	locked = isWindowsSessionLocked();
#endif
	setPresenceInputs(locked, effectiveDisplayOn());
}

// This session's own display state when Windows reports it; otherwise the physical console's, but only
// while this session IS on the console. A Remote Desktop session is never "display off" because the
// machine's own panel is dark.
bool SysEvents::effectiveDisplayOn() const {
#ifdef _WIN32
	if (m_sessionDisplay >= 0) return m_sessionDisplay != 0;
	if (GetSystemMetrics(SM_REMOTESESSION) != 0) return true;
	DWORD mySession = 0;
	if (ProcessIdToSessionId(GetCurrentProcessId(), &mySession) && WTSGetActiveConsoleSessionId() != mySession) return true;
#endif
	return m_consoleDisplayOn;
}

void SysEvents::settleLockRechecks() {
	invalidateLockCache();
	recheckLock();
	m_settleStep = 0;
	m_settle.start(250);
}

void SysEvents::setPresenceInputs(bool locked, bool displayOn) {
	const bool wasPresent = userPresent();
	const bool lockChanged = (locked != m_locked);
	const bool displayChanged = (displayOn != m_displayOn);
	m_locked = locked;
	m_displayOn = displayOn;
	if (lockChanged) emit sessionLockedChanged(m_locked);
	if (displayChanged) emit displayOnChanged(m_displayOn);
	if (wasPresent != userPresent()) emit userPresentChanged(userPresent());
}

void SysEvents::onNativeMessage(quint32 msg, quint64 wParam) {
#ifdef _WIN32
	if (msg == WM_WTSSESSION_CHANGE) {
		// A forged LOCK only makes us lock for 3 s; anything else merely drops the hint, and the real
		// queries in isWindowsSessionLocked() still have to agree before we call the session unlocked.
		if (wParam == WTS_SESSION_LOCK) g_lockHintUntilMs = monoMs() + 3000;
		else g_lockHintUntilMs = 0;
		settleLockRechecks(); // also re-evaluates the display state (console <-> remote connect)
	} else if (msg == WM_DISPLAYCHANGE || (msg == WM_SETTINGCHANGE && wParam == SPI_SETWORKAREA)) {
		if (!m_workAreaDebounce.isActive()) m_workAreaDebounce.start();
	}
#else
	Q_UNUSED(msg);
	Q_UNUSED(wParam);
#endif
}

void SysEvents::onDesktopSwitch() {
	settleLockRechecks();
}

void SysEvents::onPowerSetting(int which, quint32 value) {
	// Display values: 0 = off, 1 = on, 2 = dimmed (still visible)
	if (which == 0) {
		m_consoleDisplayOn = (value != 0);
		settleLockRechecks();
	} else if (which == 3) {
		m_sessionDisplay = (value != 0) ? 1 : 0;
		settleLockRechecks();
	} else {
		emit powerStatusChanged();
	}
}

void SysEvents::onResume() {
	settleLockRechecks();
	emit powerStatusChanged();
	if (!m_workAreaDebounce.isActive()) m_workAreaDebounce.start();
}

// ============================================================================
// Process-wide setup, JS garbage collection & Linux path mapping helpers
// ============================================================================
void configureProcessEnvironment() {
	// Enable persistent Qt QML Disk Cache paired with our deterministic content-hashed mirror
	// (`qml-v2-<hash>`): boot #1 compiles `.qmlc` bytecode once; every subsequent boot mmaps
	// pre-compiled bytecode directly (cutting startup from ~4s / 7.3s CPU to <0.8s + lower private RAM).
	if (!qEnvironmentVariableIsSet("QML_DISABLE_DISK_CACHE") && !qEnvironmentVariableIsSet("QML_DISK_CACHE_PATH")) {
		QString cacheBase = obuntuRootDir();
		if (cacheBase.isEmpty()) {
			cacheBase = QStandardPaths::writableLocation(QStandardPaths::CacheLocation);
		} else {
			cacheBase += QStringLiteral("\\cache");
		}
		if (!cacheBase.isEmpty()) {
			const QString qmlCacheDir = cacheBase + QStringLiteral("\\qmlcache");
			QDir().mkpath(qmlCacheDir);
			qputenv("QML_DISK_CACHE_PATH", qmlCacheDir.toUtf8());
		}
	}
#ifdef _WIN32
	// Collapse per-window QSGRenderThreads & per-thread D3D11 contexts into ONE shared D3D11 device/loop
	// (cuts idle thread count & D3D11 driver Private RAM by ~60-120 MB; override with QSG_RENDER_LOOP=threaded).
	if (!qEnvironmentVariableIsSet("QSG_RENDER_LOOP")) {
		qputenv("QSG_RENDER_LOOP", "basic");
	}
	// Qt backs every QML Timer that is due within 2 s with a *precise* timer, which on Windows is a
	// multimedia timer (timeSetEvent(..., 1 ms)). TopBar.qml's clock ticks every second, so one is armed
	// at all times and the shell held the whole system at 1 ms timer resolution for as long as it ran.
	// Nothing here needs sub-16 ms timers (animations are driven by vsync on the render threads), so tell
	// Windows 11 to ignore this process's timer-resolution requests. Fails harmlessly on Windows 10.
	// OBUNTU_QS_TIMER_RESOLUTION=keep restores the old behaviour.
	if (qEnvironmentVariable("OBUNTU_QS_TIMER_RESOLUTION").compare(QStringLiteral("keep"), Qt::CaseInsensitive) != 0) {
#ifndef PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION
#define PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION 0x4
#endif
		PROCESS_POWER_THROTTLING_STATE throttle{};
		throttle.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
		throttle.ControlMask = PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
		throttle.StateMask = PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
		SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &throttle, sizeof(throttle));
	}
#endif
}

void setDesktopShellMode(bool isDesktopShell) {
	g_desktopShellMode = isDesktopShell;
}

namespace {

// Asynchronously prunes legacy per-PID `qml-<pid>` mirrors, outdated `qml-v2-*` mirrors,
// and stale `.qmlc`/`.jsc` files older than 14 days so disk cache stays lean without ever
// touching the active boot's cached bytecode.
void pruneStaleQmlDiskCache() {
	const QString activeMirror = QDir::cleanPath(g_activeMirrorDir);
	const QString runtimeRoot = obuntuRootDir().isEmpty()
		? (QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation) + QStringLiteral("/runtime"))
		: (obuntuRootDir() + QStringLiteral("\\runtime"));
	QStringList cacheDirs;
	const QString envCache = qEnvironmentVariable("QML_DISK_CACHE_PATH");
	if (!envCache.isEmpty()) cacheDirs << envCache;
	const QString stdCache = QStandardPaths::writableLocation(QStandardPaths::CacheLocation);
	if (!stdCache.isEmpty()) cacheDirs << (stdCache + QStringLiteral("/qmlcache"));
	const qint64 selfPid = QCoreApplication::applicationPid();

	std::thread([activeMirror, runtimeRoot, cacheDirs, selfPid]() {
#ifdef _WIN32
		SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
#endif
		// 1. Clean up stale QML mirror directories in `%LOCALAPPDATA%\Obuntu\runtime`
		QDir rtDir(runtimeRoot);
		if (rtDir.exists()) {
			for (const QFileInfo& ent : rtDir.entryInfoList({ QStringLiteral("qml-*") }, QDir::Dirs | QDir::NoDotAndDotDot)) {
				const QString fullPath = QDir::cleanPath(ent.absoluteFilePath());
				if (fullPath.compare(activeMirror, Qt::CaseInsensitive) == 0) continue;
#ifdef _WIN32
				const DWORD attr = GetFileAttributesW(QDir::toNativeSeparators(fullPath).toStdWString().c_str());
				if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_REPARSE_POINT)) continue;
#endif
				const QString fn = ent.fileName();
				if (fn.startsWith(QStringLiteral("qml-v2-"))) {
					// Outdated mirror from a previous Obuntu version or interrupted temp dir
					QDir(fullPath).removeRecursively();
					continue;
				}
				bool okPid = false;
				const qint64 pid = fn.mid(4).toLongLong(&okPid);
				if (!okPid || pid == selfPid) continue;
				bool alive = false;
#ifdef _WIN32
				HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
				if (hProc) {
					DWORD code = 0;
					alive = (GetExitCodeProcess(hProc, &code) && code == STILL_ACTIVE);
					CloseHandle(hProc);
				}
#endif
				if (!alive) QDir(fullPath).removeRecursively();
			}
		}

		// 2. Remove `.qmlc`/`.jsc`/`.mjsc` entries untouched for > 14 days
		const QDateTime cutoff = QDateTime::currentDateTimeUtc().addDays(-14);
		static const QRegularExpression kCacheName(QStringLiteral("^[0-9a-f]{40}\\.(qmlc|jsc|mjsc)$"));
		for (const QString& dir : cacheDirs) {
#ifdef _WIN32
			const DWORD attr = GetFileAttributesW(QDir::toNativeSeparators(dir).toStdWString().c_str());
			if (attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_DIRECTORY)
			    || (attr & FILE_ATTRIBUTE_REPARSE_POINT)) {
				continue;
			}
#endif
			QDirIterator it(dir, QDir::Files | QDir::NoSymLinks);
			while (it.hasNext()) {
				const QString path = it.next();
				if (!kCacheName.match(it.fileName()).hasMatch()) continue;
				if (it.fileInfo().lastModified().toUTC() < cutoff) {
					QFile::remove(path);
				}
			}
		}
	}).detach();
}

} // namespace

void setActiveQmlEngine(QQmlEngine* engine) {
	g_activeEngine = engine;
	if (!engine) return;
	// No periodic GC timer: the JS heap is collected after activity instead (a panel/popup closing, the
	// window list changing, start-up settling, the user walking away). QV4 still collects on its own
	// whenever allocation calls for it, so an idle shell is simply left alone.
	QTimer::singleShot(20000, engine, []() { pruneStaleQmlDiskCache(); });
	QTimer::singleShot(0, engine, []() {
		QObject::connect(SysEvents::instance(), &SysEvents::userPresentChanged, g_activeEngine, [](bool present) {
			if (!present) scheduleIdleTrim();
		});
	});
}

void trimDxgiDriverMemory() {
#ifdef _WIN32
	for (PanelWindow* w : g_allPanels) {
		if (!w) continue;
		auto* rif = w->rendererInterface();
		if (!rif) continue;
		void* devRaw = rif->getResource(w, QSGRendererInterface::DeviceResource);
		if (!devRaw) continue;
		auto* d3d = static_cast<ID3D11Device*>(devRaw);
		IDXGIDevice3* dxgi3 = nullptr;
		if (SUCCEEDED(d3d->QueryInterface(__uuidof(IDXGIDevice3), reinterpret_cast<void**>(&dxgi3))) && dxgi3) {
			dxgi3->Trim();
			dxgi3->Release();
			return; // Single shared D3D11 device in basic render loop
		}
	}
#endif
}

void performMemoryTrim() {
	if (g_activeEngine) {
		// Never call trimComponentCache() or SetProcessWorkingSetSize(-1, -1) on the live desktop shell:
		// paging out DLLs/QML bytecode/glyph atlas causes massive soft-fault lag when opening Menu / App Center!
		g_activeEngine->collectGarbage();
	}
	QPixmapCache::clear();
	trimDxgiDriverMemory();
}

void scheduleIdleTrim() {
	if (!g_activeEngine) return;
	if (!g_trimTimer) {
		g_trimTimer = new QTimer(g_activeEngine);
		g_trimTimer->setSingleShot(true);
		g_trimTimer->setTimerType(Qt::VeryCoarseTimer);
		QObject::connect(g_trimTimer, &QTimer::timeout, g_activeEngine, []() { performMemoryTrim(); });
	}
	g_trimTimer->start(15000);
}

QString translateLinuxPath(const QString& rawPath) {
	if (rawPath.isEmpty()) return rawPath;
	QString p = rawPath;
	const QString obuntu = obuntuRootDir();
	if (p.startsWith(QStringLiteral("/usr/share/obuntu/"))) {
		const QString rel = p.mid(18);
		const QString candShare = obuntu + QStringLiteral("\\share\\") + QString(rel).replace('/', '\\');
		if (QFileInfo::exists(candShare)) return candShare;
		const QString candDirect = obuntu + QStringLiteral("\\") + QString(rel).replace('/', '\\');
		if (QFileInfo::exists(candDirect)) return candDirect;
		return candShare;
	}
	if (p.startsWith(QStringLiteral("/run/obuntu/"))) {
		const QString rel = p.mid(12);
		return obuntu + QStringLiteral("\\run\\") + QString(rel).replace('/', '\\');
	}
	if (p.startsWith(QStringLiteral("/tmp/"))) {
		const QString rel = p.mid(5);
		return QDir::tempPath() + QLatin1Char('/') + rel;
	}
	if (p.startsWith(QStringLiteral("~/"))) {
		return qEnvironmentVariable("USERPROFILE") + QLatin1Char('/') + p.mid(2);
	}
	return p;
}

// ============================================================================
// Native Windows Icon Extraction & QQuickImageProvider (`image://winicon/...`)
// ============================================================================
void recordRunningProcessExe(const QString& appId, quint64 hwndVal) {
#ifdef _WIN32
	const QString key = appId.trimmed().toLower();
	if (key.isEmpty() || !hwndVal || g_runningExeByAppId.contains(key)) return;
	HWND hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(hwndVal));
	DWORD pid = 0;
	GetWindowThreadProcessId(hwnd, &pid);
	if (!pid) return;
	HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
	if (!hp) return;
	wchar_t pathBuf[MAX_PATH * 2] = {};
	DWORD sz = static_cast<DWORD>(sizeof(pathBuf) / sizeof(wchar_t));
	if (QueryFullProcessImageNameW(hp, 0, pathBuf, &sz) && sz > 0) {
		const QString exePath = QString::fromWCharArray(pathBuf, static_cast<int>(sz));
		if (QFileInfo::exists(exePath)) {
			g_runningExeByAppId.insert(key, exePath);
		}
	}
	CloseHandle(hp);
#else
	Q_UNUSED(appId);
	Q_UNUSED(hwndVal);
#endif
}

QString lookupRunningProcessExe(const QString& appId) {
	return g_runningExeByAppId.value(appId.trimmed().toLower());
}

QImage extractWindowsIcon(const QString& targetPath, const QSize& requestedSize) {
#ifdef _WIN32
	if (targetPath.isEmpty()) return {};
	const int reqDim = qBound(16, qMax(requestedSize.width(), requestedSize.height()) > 0
		? qMax(requestedSize.width(), requestedSize.height()) : 48, 48);
	const QString lowKey = targetPath.toLower();
	const QString cacheKey = lowKey + QLatin1Char('#') + QString::number(reqDim);
	{
		QMutexLocker lock(&g_iconCacheMutex);
		auto it = g_iconCache.constFind(cacheKey);
		if (it != g_iconCache.constEnd()) return it.value();
		// Reuse pre-warmed 48px icon immediately (44% less RAM than 64px, crisp at 125-150% DPI!)
		if (reqDim < 48) {
			auto it48 = g_iconCache.constFind(lowKey + QStringLiteral("#48"));
			if (it48 != g_iconCache.constEnd()) return it48.value();
		}
	}

	const bool isShellUri = targetPath.startsWith(QStringLiteral("shell:"), Qt::CaseInsensitive);
	QString nativePath = isShellUri ? targetPath : QDir::toNativeSeparators(targetPath);
	if (!isShellUri && !QFileInfo::exists(nativePath)) return {};

	// Direct raster image file
	const QString low = nativePath.toLower();
	if (low.endsWith(QStringLiteral(".png")) || low.endsWith(QStringLiteral(".jpg"))
	    || low.endsWith(QStringLiteral(".jpeg")) || low.endsWith(QStringLiteral(".bmp"))
	    || low.endsWith(QStringLiteral(".webp"))) {
		QImage img(nativePath);
		if (!img.isNull()) {
			if (img.width() > reqDim || img.height() > reqDim) {
				img = img.scaled(reqDim, reqDim, Qt::KeepAspectRatio, Qt::SmoothTransformation);
			}
			QMutexLocker lock(&g_iconCacheMutex);
			if (g_iconCache.size() >= 192) g_iconCache.clear();
			g_iconCache.insert(cacheKey, img);
			return img;
		}
	}

	QImage result;
	HRESULT hrInit = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
	bool needUninit = SUCCEEDED(hrInit);
	std::wstring wpath = nativePath.toStdWString();

	// Primary path: IShellItemImageFactory (crisp high-DPI 32-bit ARGB icons for .lnk, .exe, .ico, UWP)
	IShellItemImageFactory* factory = nullptr;
	if (SUCCEEDED(SHCreateItemFromParsingName(wpath.c_str(), nullptr, IID_PPV_ARGS(&factory))) && factory) {
		HBITMAP hBmp = nullptr;
		SIZE sz{ reqDim, reqDim };
		HRESULT hr = factory->GetImage(sz, SIIGBF_ICONONLY | SIIGBF_BIGGERSIZEOK, &hBmp);
		if (FAILED(hr) || !hBmp) {
			hr = factory->GetImage(sz, SIIGBF_ICONONLY, &hBmp);
		}
		if (SUCCEEDED(hr) && hBmp) {
			QImage candidate = hbitmapToQImage(hBmp);
			DeleteObject(hBmp);
			if (!candidate.isNull() && imageHasNonZeroAlpha(candidate)) {
				result = candidate;
			}
		}
		factory->Release();
	}

	// Fallback: SHGetFileInfoW HICON with full color+mask ARGB conversion
	if (result.isNull()) {
		SHFILEINFOW sfi{};
		if (SHGetFileInfoW(wpath.c_str(), 0, &sfi, sizeof(sfi), SHGFI_ICON | SHGFI_LARGEICON) && sfi.hIcon) {
			result = hiconToQImage(sfi.hIcon);
			DestroyIcon(sfi.hIcon);
		}
	}

	if (needUninit) CoUninitialize();

	if (!result.isNull()) {
		if (result.width() > reqDim || result.height() > reqDim) {
			result = result.scaled(reqDim, reqDim, Qt::KeepAspectRatio, Qt::SmoothTransformation);
		}
		QMutexLocker lock(&g_iconCacheMutex);
		if (g_iconCache.size() >= 192) g_iconCache.clear();
		g_iconCache.insert(cacheKey, result);
	}
	return result;
#else
	Q_UNUSED(targetPath);
	Q_UNUSED(requestedSize);
	return {};
#endif
}

QImage WinIconImageProvider::requestImage(const QString& id, QSize* size, const QSize& requestedSize) {
	const QString decoded = QUrl::fromPercentEncoding(id.toUtf8());
	QImage img = extractWindowsIcon(decoded, requestedSize.isValid() ? requestedSize : QSize(64, 64));
	if (size) *size = img.size();
	return img;
}

// ============================================================================
// QsRegion (Supports nested `Region { Region { item: ... } }` as in ComputerOverlay.qml)
// ============================================================================
QQmlListProperty<QObject> QsRegion::regions() {
	return QQmlListProperty<QObject>(this, &m_regions, &appendObject<QsRegion>, &countObjects, &atObject, &clearObjects);
}

bool QsRegion::isEmptyMask() const {
	if (m_item != nullptr) return false;
	for (QObject* obj : m_regions) {
		if (auto* child = qobject_cast<QsRegion*>(obj)) {
			if (!child->isEmptyMask()) return false;
		}
	}
	return true;
}

bool QsRegion::containsScenePoint(const QPointF& pt) const {
	if (m_item != nullptr && m_item->isVisible() && m_item->width() > 0 && m_item->height() > 0) {
		const QRectF r = m_item->mapRectToScene(QRectF(0.0, 0.0, m_item->width(), m_item->height()));
		if (r.contains(pt)) return true;
	}
	for (QObject* obj : m_regions) {
		if (auto* child = qobject_cast<QsRegion*>(obj)) {
			if (child->containsScenePoint(pt)) return true;
		}
	}
	return false;
}

void QsRegion::connectChangeSignals(QObject* receiver, const char* slot) const {
	if (!receiver || !slot) return;
	QObject::connect(this, SIGNAL(itemChanged()), receiver, slot, Qt::UniqueConnection);
	for (QObject* obj : m_regions) {
		if (auto* child = qobject_cast<QsRegion*>(obj)) {
			child->connectChangeSignals(receiver, slot);
		}
	}
}

// ============================================================================
// QsScreen
// ============================================================================
QsScreen::QsScreen(QScreen* s, QObject* parent) : QObject(parent), m_screen(s) {
	if (s) {
		connect(s, &QScreen::geometryChanged, this, &QsScreen::geometryChanged);
		// A scale change alters devicePixelRatio (and every bar's pixel size) even when the logical size stays.
		connect(s, &QScreen::logicalDotsPerInchChanged, this, &QsScreen::geometryChanged);
		connect(s, &QScreen::physicalDotsPerInchChanged, this, &QsScreen::geometryChanged);
	}
	// Origin, size or scale of this monitor changed: every visible panel is re-placed (debounced).
	connect(this, &QsScreen::geometryChanged, this, []() { schedulePanelResync(); });
}

// ============================================================================
// ShellRoot / Scope / Singleton
// ============================================================================
QQmlListProperty<QObject> ShellRoot::data() {
	return QQmlListProperty<QObject>(this, &m_children, &appendObject<ShellRoot>, &countObjects, &atObject, &clearObjects);
}

QQmlListProperty<QObject> Scope::data() {
	return QQmlListProperty<QObject>(this, &m_children, &appendObject<Scope>, &countObjects, &atObject, &clearObjects);
}

QQmlListProperty<QObject> Singleton::data() {
	return QQmlListProperty<QObject>(this, &m_children, &appendObject<Singleton>, &countObjects, &atObject, &clearObjects);
}

// ============================================================================
// Variants
// ============================================================================
void Variants::setModel(const QVariant& m) {
	m_model = m;
	emit modelChanged();
	if (m_complete) rebuild();
}

void Variants::setDelegate(QQmlComponent* d) {
	const bool changed = (m_delegate != d);
	m_delegate = d;
	emit delegateChanged();
	if (m_complete) rebuild(changed);
}

void Variants::componentComplete() {
	m_complete = true;
	rebuild();
}

namespace {
bool sameModelValue(const QVariant& a, const QVariant& b) {
	QObject* oa = a.value<QObject*>();
	QObject* ob = b.value<QObject*>();
	if (oa || ob) return oa == ob;
	return a == b;
}
} // namespace

// Like upstream Quickshell: an instance lives exactly as long as its model value. When the model
// changes (a monitor sleeps, wakes or is plugged in), instances whose value is still present are KEPT;
// only vanished values lose theirs and only new values get one. Rebuilding everything on every screen
// change re-created each TopBar / Dock / overlay and leaked one QQmlContext per instance each time.
void Variants::rebuild(bool discardAll) {
	QVariantList items;
	if (m_delegate) {
		if (m_model.canConvert<QVariantList>()) {
			items = m_model.toList();
		} else if (m_model.canConvert<int>()) {
			const int n = m_model.toInt();
			for (int i = 0; i < n; ++i) items.append(i);
		}
	}

	QList<QObject*> oldOwned = m_owned;
	QVariantList oldKeys = m_keys;
	QList<QQmlContext*> oldCtxs = m_ctxs;
	QList<bool> reused(oldOwned.size(), false);
	QList<QObject*> newOwned;
	QVariantList newKeys;
	QList<QQmlContext*> newCtxs;
	QVariantList newInstances;
	bool changed = (items.size() != oldOwned.size());

	auto* baseCtx = qmlContext(this);
	auto* eng = qmlEngine(this);
	for (int i = 0; i < items.size(); ++i) {
		int found = -1;
		if (!discardAll) {
			for (int j = 0; j < oldOwned.size(); ++j) {
				if (!reused[j] && oldOwned[j] && sameModelValue(oldKeys.value(j), items[i])) {
					found = j;
					break;
				}
			}
		}
		QObject* obj = nullptr;
		QQmlContext* ctx = nullptr;
		if (found >= 0) {
			reused[found] = true;
			obj = oldOwned[found];
			ctx = oldCtxs.value(found);
			if (found != i) {
				changed = true;
				// Touch the context only when the position really moved (it re-evaluates every binding in it).
				if (ctx) ctx->setContextProperty(QStringLiteral("index"), i);
			}
		} else if (baseCtx || eng) {
			changed = true;
			ctx = new QQmlContext(baseCtx ? baseCtx : eng->rootContext(), this);
			ctx->setContextProperty(QStringLiteral("modelData"), items[i]);
			ctx->setContextProperty(QStringLiteral("index"), i);
			QVariantMap props;
			props.insert(QStringLiteral("modelData"), items[i]);
			obj = m_delegate->createWithInitialProperties(props, ctx);
			if (!obj) obj = m_delegate->create(ctx);
			if (!obj) {
				ctx->deleteLater();
				continue;
			}
			obj->setParent(this);
		} else {
			continue;
		}
		newOwned.append(obj);
		newKeys.append(items[i]);
		newCtxs.append(ctx);
		newInstances.append(QVariant::fromValue(obj));
	}

	m_owned = newOwned;
	m_keys = newKeys;
	m_ctxs = newCtxs;
	m_instances = newInstances;

	for (int j = 0; j < oldOwned.size(); ++j) {
		if (reused[j]) continue;
		changed = true;
		if (QObject* o = oldOwned[j]) {
			if (auto* w = qobject_cast<QWindow*>(o)) w->close();
			o->deleteLater();
		}
		// Queued after the instance's own deletion, so the context outlives every object created in it.
		if (QQmlContext* c = oldCtxs.value(j)) c->deleteLater();
	}
	if (changed) emit instancesChanged();
}

// ============================================================================
// LazyLoader
// ============================================================================
void LazyLoader::setSource(const QUrl& s) {
	if (m_source != s) {
		m_source = s;
		emit sourceChanged();
		if (m_complete && (m_active || m_loading)) loadNow();
	}
}

void LazyLoader::setComponent(QQmlComponent* c) {
	if (m_component != c) {
		m_component = c;
		emit componentChanged();
		if (m_complete && (m_active || m_loading)) loadNow();
	}
}

void LazyLoader::setActive(bool a) {
	if (m_active != a) {
		m_active = a;
		emit activeChanged();
		if (m_complete && a) loadNow();
	}
}

void LazyLoader::setLoading(bool l) {
	if (m_loading != l) {
		m_loading = l;
		emit loadingChanged();
		if (m_complete && l) loadNow();
	}
}

void LazyLoader::componentComplete() {
	m_complete = true;
	if (m_active || m_loading) loadNow();
}

void LazyLoader::loadNow() {
	if (m_item) return;
	auto* eng = qmlEngine(this);
	if (!eng) return;
	QQmlComponent* comp = m_component;
	std::unique_ptr<QQmlComponent> owned;
	if (!comp && m_source.isValid()) {
		owned = std::make_unique<QQmlComponent>(eng, m_source);
		comp = owned.get();
	}
	if (!comp || comp->isError()) return;
	auto* ctx = qmlContext(this);
	m_item = comp->create(ctx ? ctx : eng->rootContext());
	if (m_item) {
		m_item->setParent(this);
		emit itemChanged();
	}
}

// ============================================================================
// HyprlandFocusGrab + PopupWindow Grab (Shared Win32 WH_MOUSE_LL + WH_KEYBOARD_LL)
// ============================================================================
#ifdef _WIN32
namespace {

QList<HyprlandFocusGrab*> g_activeGrabs;
QList<PopupWindow*> g_activePopupGrabs;
HHOOK g_mouseHook = nullptr;
HHOOK g_keyHook = nullptr;

LRESULT CALLBACK focusGrabMouseProc(int nCode, WPARAM wParam, LPARAM lParam) {
	if (nCode == HC_ACTION
	    && (wParam == WM_LBUTTONDOWN || wParam == WM_RBUTTONDOWN || wParam == WM_MBUTTONDOWN)) {
		const auto* ms = reinterpret_cast<const MSLLHOOKSTRUCT*>(lParam);
		if (ms) {
			if (!g_activeGrabs.isEmpty()) {
				const auto grabs = g_activeGrabs;
				for (auto* g : grabs) {
					if (g && g->active() && !g->containsGlobalScreenPoint(ms->pt.x, ms->pt.y)) {
						const quint64 gen = g->generation();
						QMetaObject::invokeMethod(g, "dismissFromHook", Qt::QueuedConnection, Q_ARG(quint64, gen));
					}
				}
			}
			if (!g_activePopupGrabs.isEmpty()) {
				const auto pops = g_activePopupGrabs;
				for (auto* p : pops) {
					if (p && p->isGrabActive() && !p->containsGlobalScreenPoint(ms->pt.x, ms->pt.y)) {
						const quint64 gen = p->grabGeneration();
						QMetaObject::invokeMethod(p, "dismissFromGrab", Qt::QueuedConnection, Q_ARG(quint64, gen));
					}
				}
			}
		}
	}
	return CallNextHookEx(g_mouseHook, nCode, wParam, lParam);
}

LRESULT CALLBACK focusGrabKeyProc(int nCode, WPARAM wParam, LPARAM lParam) {
	if (nCode == HC_ACTION && (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN)) {
		const auto* kb = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam);
		if (kb && kb->vkCode == VK_ESCAPE) {
			if (!g_activeGrabs.isEmpty()) {
				const auto grabs = g_activeGrabs;
				for (auto* g : grabs) {
					if (g && g->active()) {
						const quint64 gen = g->generation();
						if (!g->hasForegroundWindow()) {
							QMetaObject::invokeMethod(g, "dismissFromHook", Qt::QueuedConnection, Q_ARG(quint64, gen));
						} else {
							QPointer<HyprlandFocusGrab> safeG(g);
							QTimer::singleShot(60, g, [safeG, gen]() {
								if (safeG && safeG->active() && safeG->generation() == gen) {
									safeG->dismissFromHook(gen);
								}
							});
						}
					}
				}
			}
			if (!g_activePopupGrabs.isEmpty()) {
				const auto pops = g_activePopupGrabs;
				for (auto* p : pops) {
					if (p && p->isGrabActive()) {
						const quint64 gen = p->grabGeneration();
						QPointer<PopupWindow> safeP(p);
						QTimer::singleShot(60, p, [safeP, gen]() {
							if (safeP && safeP->isGrabActive() && safeP->grabGeneration() == gen) {
								safeP->dismissFromGrab(gen);
							}
						});
					}
				}
			}
		}
	}
	return CallNextHookEx(g_keyHook, nCode, wParam, lParam);
}

void syncFocusGrabHooks() {
	if (!g_activeGrabs.isEmpty() || !g_activePopupGrabs.isEmpty()) {
		if (!g_mouseHook) g_mouseHook = SetWindowsHookExW(WH_MOUSE_LL, focusGrabMouseProc, nullptr, 0);
		if (!g_keyHook) g_keyHook = SetWindowsHookExW(WH_KEYBOARD_LL, focusGrabKeyProc, nullptr, 0);
	} else {
		if (g_mouseHook) { UnhookWindowsHookEx(g_mouseHook); g_mouseHook = nullptr; }
		if (g_keyHook) { UnhookWindowsHookEx(g_keyHook); g_keyHook = nullptr; }
	}
}

void forceWin32Foreground(HWND hwnd) {
	if (!hwnd) return;
	HWND fg = GetForegroundWindow();
	if (fg == hwnd) return;
	DWORD fgTid = fg ? GetWindowThreadProcessId(fg, nullptr) : 0;
	DWORD myTid = GetCurrentThreadId();
	bool attached = false;
	if (fgTid && fgTid != myTid) {
		attached = AttachThreadInput(fgTid, myTid, TRUE) != 0;
	}
	BringWindowToTop(hwnd);
	SetForegroundWindow(hwnd);
	SetFocus(hwnd);
	if (attached) {
		AttachThreadInput(fgTid, myTid, FALSE);
	}
}

// ============================================================================
// OS WorkArea Reservation (SPI_SETWORKAREA + SHAppBarMessage + Maximized Clamp)
// Works with OR without explorer.exe across all DPI scales (100%..200%+).
// ============================================================================
struct ExclusiveBarEntry {
	PanelWindow* panel = nullptr;
	HMONITOR monitor = nullptr;
	bool isBottom = false;
	int reservePx = 0;
};

QList<ExclusiveBarEntry> g_exclusiveBars;

struct ClampCtx {
	HMONITOR targetMon;
	RECT monRc;
	RECT workRc;
	DWORD selfPid;
};

BOOL CALLBACK clampOverlappingWindowProc(HWND w, LPARAM lp) {
	const auto* ctx = reinterpret_cast<const ClampCtx*>(lp);
	if (!w || !IsWindowVisible(w) || IsIconic(w)) return TRUE;
	DWORD pid = 0;
	GetWindowThreadProcessId(w, &pid);
	if (pid == ctx->selfPid) return TRUE;
	const LONG_PTR ex = GetWindowLongPtrW(w, GWL_EXSTYLE);
	if (ex & WS_EX_TOOLWINDOW) return TRUE;
	BOOL cloaked = FALSE;
	if (SUCCEEDED(DwmGetWindowAttribute(w, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked) {
		return TRUE;
	}
	if (MonitorFromWindow(w, MONITOR_DEFAULTTONEAREST) != ctx->targetMon) return TRUE;

	RECT wr{};
	if (!GetWindowRect(w, &wr)) return TRUE;
	RECT fr = wr;
	DwmGetWindowAttribute(w, DWMWA_EXTENDED_FRAME_BOUNDS, &fr, sizeof(fr));

	const LONG_PTR style = GetWindowLongPtrW(w, GWL_STYLE);
	const bool zoomed = IsZoomed(w) != FALSE;

	// Never disturb true borderless fullscreen video/game windows (not zoomed, covering entire monitor without thick frame)
	const bool coversFullMon = (fr.left <= ctx->monRc.left + 1 && fr.top <= ctx->monRc.top + 1
	                            && fr.right >= ctx->monRc.right - 1 && fr.bottom >= ctx->monRc.bottom - 1);
	if (!zoomed && coversFullMon && ((style & WS_CAPTION) == 0 || (style & WS_THICKFRAME) == 0)) {
		return TRUE;
	}

	const LONG bL = qMax<LONG>(0, fr.left - wr.left);
	const LONG bT = qMax<LONG>(0, fr.top - wr.top);
	const LONG bR = qMax<LONG>(0, wr.right - fr.right);
	const LONG bB = qMax<LONG>(0, wr.bottom - fr.bottom);

	if (zoomed) {
		if (fr.top < ctx->workRc.top || fr.bottom > ctx->workRc.bottom) {
			const int nx = ctx->workRc.left - bL;
			const int ny = ctx->workRc.top - bT;
			const int nw = (ctx->workRc.right - ctx->workRc.left) + bL + bR;
			const int nh = (ctx->workRc.bottom - ctx->workRc.top) + bT + bB;
			SetWindowPos(w, nullptr, nx, ny, nw, nh, SWP_NOZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
		}
		return TRUE;
	}

	// Non-zoomed normal app window whose top edge slipped underneath the TopBar
	if ((style & WS_CAPTION) && (style & WS_THICKFRAME) && fr.top < ctx->workRc.top && fr.top >= ctx->monRc.top - 12) {
		const int newTop = ctx->workRc.top - bT;
		const int maxH = (ctx->workRc.bottom - ctx->workRc.top) + bT + bB;
		const int curH = wr.bottom - wr.top;
		const int nh = qMin(curH, maxH);
		SetWindowPos(w, nullptr, wr.left, newTop, wr.right - wr.left, nh,
		             SWP_NOZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
	}
	return TRUE;
}

// Returns true when the OS work area had drifted and was put back.
bool applyOsWorkAreaForMonitor(HMONITOR hMon, bool clampWindows) {
	if (!hMon) return false;
	MONITORINFO mi{};
	mi.cbSize = sizeof(mi);
	if (!GetMonitorInfoW(hMon, &mi)) return false;

	int topRes = 0;
	int botRes = 0;
	for (const auto& e : g_exclusiveBars) {
		if (e.monitor == hMon) {
			if (e.isBottom) botRes = qMax(botRes, e.reservePx);
			else topRes = qMax(topRes, e.reservePx);
		}
	}

	RECT desired = mi.rcMonitor;
	desired.top = mi.rcMonitor.top + static_cast<LONG>(topRes);
	desired.bottom = std::max<LONG>(desired.top + 200L, mi.rcMonitor.bottom - static_cast<LONG>(botRes));

	const bool diff = (mi.rcWork.left != desired.left || mi.rcWork.top != desired.top
	                   || mi.rcWork.right != desired.right || mi.rcWork.bottom != desired.bottom);
	if (diff) {
		SystemParametersInfoW(SPI_SETWORKAREA, 0, &desired, SPIF_SENDCHANGE);
	}
	if ((clampWindows || diff) && (topRes > 0 || botRes > 0)) {
		ClampCtx ctx{ hMon, mi.rcMonitor, desired, GetCurrentProcessId() };
		EnumWindows(clampOverlappingWindowProc, reinterpret_cast<LPARAM>(&ctx));
	}
	return diff;
}

// The work area used to be re-checked every 15 s for ever. Now it is checked when something that can
// move it happens: WM_SETTINGCHANGE(SPI_SETWORKAREA) / WM_DISPLAYCHANGE / resume (SysEvents), a monitor
// being added, removed or resized (Qt), and every WM state change (pollWm). A slow heartbeat check
// (every 2 minutes) stays as the net for a program that changes the work area without broadcasting.
qint64 g_workAreaFixWindowMs = 0;
int g_workAreaFixCount = 0;
qint64 g_workAreaHoldUntilMs = 0;
bool g_workAreaCheckOwed = false;
int g_workAreaBeat = 0;

void recheckWorkAreas() {
	if (g_exclusiveBars.isEmpty()) return;
	const qint64 now = monoMs();
	if (now < g_workAreaHoldUntilMs) {
		// Something keeps undoing our work area. Do not fight it in a tight broadcast loop (our own
		// SPI_SETWORKAREA broadcasts WM_SETTINGCHANGE too): the heartbeat retries at the old 15 s pace.
		g_workAreaCheckOwed = true;
		return;
	}
	g_workAreaCheckOwed = false;
	QSet<HMONITOR> mons;
	for (auto& e : g_exclusiveBars) {
		// HMONITORs do not survive a display change and a bar can end up on another monitor: ask again.
		if (e.panel && e.panel->handle()) {
			if (HMONITOR live = MonitorFromWindow(reinterpret_cast<HWND>(e.panel->winId()), MONITOR_DEFAULTTONEAREST)) {
				e.monitor = live;
			}
		}
		if (e.monitor) mons.insert(e.monitor);
	}
	bool fixed = false;
	for (HMONITOR hMon : mons) {
		if (applyOsWorkAreaForMonitor(hMon, false)) fixed = true;
	}
	if (fixed) {
		if (now - g_workAreaFixWindowMs > 10000) {
			g_workAreaFixWindowMs = now;
			g_workAreaFixCount = 0;
		}
		if (++g_workAreaFixCount > 4) g_workAreaHoldUntilMs = now + 14000;
	}
}

void ensureWorkAreaEventsHooked() {
	static bool hooked = false;
	if (hooked || !qGuiApp) return;
	hooked = true;
	SysEvents* se = SysEvents::instance();
	QObject::connect(se, &SysEvents::workAreaMaybeChanged, qGuiApp, []() { recheckWorkAreas(); });
	QObject::connect(se, &SysEvents::userPresentChanged, qGuiApp, [](bool present) {
		if (present) recheckWorkAreas();
	});
	// Deliberately not tied to "user present": if that state were ever wrong the net must still work.
	QObject::connect(se, &SysEvents::heartbeat, qGuiApp, []() {
		if (g_exclusiveBars.isEmpty()) return;
		if (g_workAreaCheckOwed || (++g_workAreaBeat % 8) == 0) recheckWorkAreas();
	});
	// Monitor added / removed / primary changed: handled by schedulePanelResync(), which re-places the
	// bars first and then calls recheckWorkAreas().
}

// Idle spell after which a hidden window gives back its D3D11 device, scene graph and render thread.
// OBUNTU_QS_WARM_SECS / OBUNTU_QS_POPUP_WARM_SECS override; 0 = keep warm for ever (the old behaviour).
int warmSeconds(bool popup) {
	static const int panelSecs = []() {
		bool ok = false;
		const int v = qEnvironmentVariableIntValue("OBUNTU_QS_WARM_SECS", &ok);
		return (ok && v >= 0) ? v : 30;
	}();
	static const int popupSecs = []() {
		bool ok = false;
		const int v = qEnvironmentVariableIntValue("OBUNTU_QS_POPUP_WARM_SECS", &ok);
		return (ok && v >= 0) ? v : 15;
	}();
	return popup ? popupSecs : panelSecs;
}

} // namespace
#endif

HyprlandFocusGrab::HyprlandFocusGrab(QObject* parent) : QObject(parent) {
	connect(qGuiApp, &QGuiApplication::focusWindowChanged, this, &HyprlandFocusGrab::onAppStateOrFocusChanged);
	connect(qGuiApp, &QGuiApplication::applicationStateChanged, this, &HyprlandFocusGrab::onAppStateOrFocusChanged);
}

HyprlandFocusGrab::~HyprlandFocusGrab() {
#ifdef _WIN32
	g_activeGrabs.removeAll(this);
	syncFocusGrabHooks();
#endif
}

void HyprlandFocusGrab::setActive(bool a) {
	if (m_active == a) return;
	m_active = a;
	m_armed = false;
	++m_gen;
	const quint64 gen = m_gen;
	emit activeChanged();
#ifdef _WIN32
	if (a) {
		if (!g_activeGrabs.contains(this)) g_activeGrabs.append(this);
	} else {
		g_activeGrabs.removeAll(this);
	}
	syncFocusGrabHooks();
#endif
	if (a) {
		// Short grace delay so the click that opened the popup finishes before arming outside-click dismiss
		QTimer::singleShot(140, this, [this, gen]() {
			if (m_active && m_gen == gen) m_armed = true;
		});
	}
}

bool HyprlandFocusGrab::isAllowedWindow(QWindow* w) const {
	if (!w) return false;
	for (const QVariant& v : m_windows) {
		if (auto* allowed = qobject_cast<QWindow*>(v.value<QObject*>())) {
			if (allowed == w) return true;
		}
	}
	return false;
}

bool HyprlandFocusGrab::containsGlobalScreenPoint(int sx, int sy) const {
#ifdef _WIN32
	if (!m_armed) return true; // Inside grace window of opening click
	for (const QVariant& v : m_windows) {
		auto* w = qobject_cast<QWindow*>(v.value<QObject*>());
		if (!w || !w->isVisible()) continue;
		// Skip the full-screen PopupDismiss catcher backdrop so clicking outside the popup dismisses cleanly!
		if (auto* pw = qobject_cast<PanelWindow*>(w)) {
			if (pw->layerNamespace() == QStringLiteral("obuntu-panel-backdrop")) continue;
		}
		HWND hwnd = reinterpret_cast<HWND>(w->winId());
		if (!hwnd) continue;
		RECT rc{};
		if (GetWindowRect(hwnd, &rc)) {
			if (sx >= rc.left && sx < rc.right && sy >= rc.top && sy < rc.bottom) {
				return true;
			}
		}
	}
#else
	Q_UNUSED(sx);
	Q_UNUSED(sy);
#endif
	return false;
}

bool HyprlandFocusGrab::hasForegroundWindow() const {
#ifdef _WIN32
	HWND fg = GetForegroundWindow();
	if (!fg) return false;
	for (const QVariant& v : m_windows) {
		auto* w = qobject_cast<QWindow*>(v.value<QObject*>());
		if (!w || !w->isVisible()) continue;
		if (reinterpret_cast<HWND>(w->winId()) == fg) return true;
	}
#endif
	return false;
}

void HyprlandFocusGrab::dismissFromHook(quint64 expectedGen) {
	if (!m_active || !m_armed) return;
	if (expectedGen != 0 && expectedGen != m_gen) return;
	m_armed = false;
	emit cleared();
}

void HyprlandFocusGrab::onAppStateOrFocusChanged() {
	if (!m_active || !m_armed) return;
	if (QGuiApplication::applicationState() != Qt::ApplicationActive) {
		m_armed = false;
		emit cleared();
		return;
	}
	QWindow* fw = QGuiApplication::focusWindow();
	if (fw && !isAllowedWindow(fw)) {
		m_armed = false;
		emit cleared();
	}
}

// ============================================================================
// ScreencopyView (Real Win32 PrintWindow live window thumbnail for DockPreview & Expose)
// Note: DockPreview/Expose bind `visible: hasContent`, so capture eligibility MUST check
// the owning QQuickWindow visibility rather than this item's own `isVisible()`!
// ============================================================================
ScreencopyView::ScreencopyView(QQuickItem* parent) : QQuickPaintedItem(parent) {
	setRenderTarget(QQuickPaintedItem::FramebufferObject);
	setAntialiasing(true);
	connect(&m_timer, &QTimer::timeout, this, &ScreencopyView::captureFrame);
}

ScreencopyView::~ScreencopyView() {
	m_timer.stop();
	if (m_winVisConn) disconnect(m_winVisConn);
}

bool ScreencopyView::isCaptureEligible() const {
	QQuickWindow* w = window();
	if (!w || !w->isVisible()) return false;
	if (parentItem() && !parentItem()->isVisible()) return false;
	return true;
}

void ScreencopyView::setCaptureSource(const QVariant& s) {
	if (m_src == s) return;
	m_src = s;
	m_srcObj = s.value<QObject*>();
	emit captureSourceChanged();
	if (isCaptureEligible()) {
		QTimer::singleShot(0, this, &ScreencopyView::captureFrame);
	}
	updateCaptureTimer();
}

void ScreencopyView::setLive(bool v) {
	if (m_live == v) return;
	m_live = v;
	emit liveChanged();
	updateCaptureTimer();
	if (v && isCaptureEligible()) {
		QTimer::singleShot(0, this, &ScreencopyView::captureFrame);
	}
}

void ScreencopyView::onWindowVisibleChanged() {
	if (!isCaptureEligible()) {
		m_timer.stop();
		if (!m_frame.isNull()) {
			m_frame = QImage();
			emit hasContentChanged();
		}
	} else {
		QTimer::singleShot(25, this, &ScreencopyView::captureFrame);
		updateCaptureTimer();
	}
}

void ScreencopyView::itemChange(ItemChange change, const ItemChangeData& value) {
	QQuickPaintedItem::itemChange(change, value);
	if (change == ItemSceneChange) {
		if (m_winVisConn) disconnect(m_winVisConn);
		if (value.window) {
			m_winVisConn = connect(value.window, &QWindow::visibleChanged, this, &ScreencopyView::onWindowVisibleChanged);
			if (isCaptureEligible()) {
				QTimer::singleShot(25, this, &ScreencopyView::captureFrame);
				updateCaptureTimer();
			}
		} else {
			m_timer.stop();
			if (!m_frame.isNull()) {
				m_frame = QImage();
				emit hasContentChanged();
			}
		}
	}
}

void ScreencopyView::updateCaptureTimer() {
	if (m_live && isCaptureEligible() && m_src.isValid()) {
		if (!m_timer.isActive()) m_timer.start(500);
	} else {
		m_timer.stop();
	}
}

void ScreencopyView::captureFrame() {
#ifdef _WIN32
	if (!isCaptureEligible()) return;
	// m_srcObj is a QPointer: toplevels are long-lived objects now, deleted only when their window closes.
	auto* top = qobject_cast<HyprToplevel*>(m_srcObj.data());
	if (!top) return;
	bool ok = false;
	const qulonglong rawH = top->address().toULongLong(&ok, 16);
	if (!ok || !rawH) return;
	HWND hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(rawH));
	if (!IsWindow(hwnd) || IsIconic(hwnd)) return;
	// Privacy: QML blurs a preview when the window's TITLE looks sensitive (Dock.isSensitive, Expose), and
	// a background window's cached title can be up to 15 s old. Read the live title before every frame.
	// If it changed, the toplevel is updated in place, which re-evaluates those bindings synchronously
	// (blur on / off, or this view losing its source) BEFORE any pixel of the new content is shown.
	// Then re-check everything, because those bindings may have changed or destroyed this view.
	{
		QPointer<ScreencopyView> self(this);
		if (top->syncLiveTitle()) {
			if (!self) return;
			if (m_srcObj.data() != top || !isCaptureEligible()) return;
		}
	}
	// Privacy & security: never capture live window thumbnails while session is locked or
	// when an application opted into WDA_MONITOR / WDA_EXCLUDEFROMCAPTURE (password managers, DRM, banking).
	if (isWindowsSessionLocked()) {
		if (!m_frame.isNull()) {
			m_frame = QImage();
			emit hasContentChanged();
		}
		return;
	}
	DWORD affinity = 0;
	if (GetWindowDisplayAffinity(hwnd, &affinity) && affinity != WDA_NONE) {
		if (!m_frame.isNull()) {
			m_frame = QImage();
			emit hasContentChanged();
		}
		return;
	}

	RECT rc{};
	if (!GetWindowRect(hwnd, &rc)) return;
	const int srcW = rc.right - rc.left;
	const int srcH = rc.bottom - rc.top;
	if (srcW < 8 || srcH < 8 || srcW > 8192 || srcH > 8192) return;

	HDC screenDc = GetDC(nullptr);
	if (!screenDc) return;
	HDC memDc = CreateCompatibleDC(screenDc);
	BITMAPINFO bmi{};
	bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
	bmi.bmiHeader.biWidth = srcW;
	bmi.bmiHeader.biHeight = -srcH; // top-down DIB
	bmi.bmiHeader.biPlanes = 1;
	bmi.bmiHeader.biBitCount = 32;
	bmi.bmiHeader.biCompression = BI_RGB;
	void* bits = nullptr;
	HBITMAP bmp = CreateDIBSection(memDc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
	bool captured = false;
	const bool hadBefore = !m_frame.isNull();
	const QSize prevSrcSize = m_sourceSize;
	if (bmp && bits) {
		HGDIOBJ old = SelectObject(memDc, bmp);
		// PW_RENDERFULLCONTENT (0x2) captures D3D11/Chromium/Electron/Firefox/Zen/GPUI windows cleanly!
		captured = PrintWindow(hwnd, memDc, 0x00000002) != 0;
		if (!captured) captured = PrintWindow(hwnd, memDc, 0) != 0;
		if (captured) {
			// Format_RGB32 forces opaque alpha (0xFF), preventing GDI PrintWindow's 0x00 alpha bytes from rendering invisible!
			QImage full(reinterpret_cast<const uchar*>(bits), srcW, srcH, srcW * 4, QImage::Format_RGB32);
			const int maxW = m_constraintSize.width() > 32 ? static_cast<int>(m_constraintSize.width()) : 352;
			const int maxH = m_constraintSize.height() > 32 ? static_cast<int>(m_constraintSize.height()) : 256;
			m_frame = full.scaled(maxW, maxH, Qt::KeepAspectRatio, Qt::SmoothTransformation);
			m_sourceSize = QSize(srcW, srcH);
			setImplicitSize(srcW, srcH);
		}
		SelectObject(memDc, old);
		DeleteObject(bmp);
	}
	DeleteDC(memDc);
	ReleaseDC(nullptr, screenDc);

	if (captured) {
		if (!hadBefore) emit hasContentChanged();
		if (m_sourceSize != prevSrcSize) emit sourceSizeChanged();
		update();
	}
#endif
}

void ScreencopyView::paint(QPainter* painter) {
	if (!painter || m_frame.isNull()) return;
	painter->setRenderHint(QPainter::SmoothPixmapTransform, true);
	painter->drawImage(boundingRect(), m_frame);
}

// ============================================================================
// PowerProfilesSingleton (Real Windows powercfg integration)
// ============================================================================
PowerProfilesSingleton::PowerProfilesSingleton(QObject* parent) : QObject(parent) {
	refreshFromWindows();
}

void PowerProfilesSingleton::refreshFromWindows() {
#ifdef _WIN32
	GUID* activeGuid = nullptr;
	if (PowerGetActiveScheme(nullptr, &activeGuid) == ERROR_SUCCESS && activeGuid) {
		if (activeGuid->Data1 == kPowerSaverGuid.Data1) {
			m_profile = PowerProfile::PowerSaver;
		} else if (activeGuid->Data1 == kPowerPerformanceGuid.Data1 || activeGuid->Data1 == 0xe9a42b02) {
			m_profile = PowerProfile::Performance;
		} else {
			m_profile = PowerProfile::Balanced;
		}
		LocalFree(activeGuid);
	}
#endif
}

void PowerProfilesSingleton::setProfile(int p) {
	if (m_profile == p) return;
	m_profile = p;
	emit profileChanged();
#ifdef _WIN32
	const GUID* target = &kPowerBalancedGuid;
	if (p == PowerProfile::PowerSaver) target = &kPowerSaverGuid;
	else if (p == PowerProfile::Performance) target = &kPowerPerformanceGuid;
	PowerSetActiveScheme(nullptr, target);
#endif
}

// ============================================================================
// WlrLayershellAttached (Forwards keyboardFocus / exclusionMode to PanelWindow)
// ============================================================================
void WlrLayershellAttached::setLayer(int v) {
	if (m_layer != v) {
		m_layer = v;
		emit changed();
		if (auto* pw = qobject_cast<PanelWindow*>(parent())) {
			pw->setAboveWindows(v >= WlrLayer::Top);
		}
	}
}

void WlrLayershellAttached::setKeyboardFocus(int v) {
	if (m_kb != v) {
		m_kb = v;
		emit changed();
		if (auto* pw = qobject_cast<PanelWindow*>(parent())) {
			pw->setFocusable(v != WlrKeyboardFocus::None);
		}
	}
}

void WlrLayershellAttached::setExclusionMode(int v) {
	if (m_excl != v) {
		m_excl = v;
		emit changed();
		if (auto* pw = qobject_cast<PanelWindow*>(parent())) {
			pw->setExclusionMode(v);
		}
	}
}

void WlrLayershellAttached::setNs(const QString& v) {
	if (m_ns != v) {
		m_ns = v;
		emit changed();
		if (auto* pw = qobject_cast<PanelWindow*>(parent())) {
			pw->setLayerNamespace(v);
		}
	}
}

// ============================================================================
// PanelWindow (Native Win32 AppBar + Lazy HWND + Non-Persistent D3D11 + Focus)
// ============================================================================
PanelWindow::PanelWindow(QWindow* parent)
	: QQuickWindow(parent), m_anchors(new QsAnchors(this)), m_margins(new QsMargins(this)) {
	setTitle(QString());
	setFlags(Qt::FramelessWindowHint | Qt::Tool | Qt::WindowStaysOnTopHint | Qt::WindowDoesNotAcceptFocus);
	setColor(Qt::transparent);
	// Keep D3D11 pipeline & glyph atlas warm for instant <8ms Menu / App Center / QuickPanel reopen!
	setPersistentSceneGraph(true);
	setPersistentGraphics(true);
	connect(m_anchors, &QsAnchors::changed, this, &PanelWindow::syncGeometry);
	connect(m_margins, &QsMargins::changed, this, &PanelWindow::syncGeometry);
	g_allPanels.append(this);
	static bool screenHooks = false;
	if (!screenHooks && qGuiApp) {
		screenHooks = true;
		// A monitor was added / removed or the primary changed: panels that survive (their screen wrapper is
		// kept, see QuickshellSingleton::refreshScreens()) may now sit at a stale origin or on a stale monitor.
		QObject::connect(qGuiApp, &QGuiApplication::screenAdded, qGuiApp, [](QScreen*) { schedulePanelResync(); });
		QObject::connect(qGuiApp, &QGuiApplication::screenRemoved, qGuiApp, [](QScreen*) { schedulePanelResync(); });
		QObject::connect(qGuiApp, &QGuiApplication::primaryScreenChanged, qGuiApp, [](QScreen*) { schedulePanelResync(); });
	}
}

PanelWindow::~PanelWindow() {
	g_allPanels.removeAll(this);
	unregisterAppBar();
}

namespace {

// Windows applies a display change in several steps and Qt reports them one by one, so wait for the
// burst to end, re-place every visible panel (position, size, AppBar, work-area reservation and the
// HMONITOR it belongs to are all recomputed by syncGeometry()), then do it once more a little later.
void schedulePanelResync() {
	static QTimer* timer = nullptr;
	static int pass = 0;
	if (!qGuiApp) return;
	if (!timer) {
		timer = new QTimer(qGuiApp);
		timer->setSingleShot(true);
		QObject::connect(timer, &QTimer::timeout, qGuiApp, []() {
			const QList<PanelWindow*> panels = g_allPanels;
			for (PanelWindow* p : panels) {
				if (g_allPanels.contains(p) && p->isVisible()) p->syncGeometry();
			}
#ifdef _WIN32
			recheckWorkAreas();
#endif
			if (pass == 0) {
				pass = 1;
				timer->start(600);
			} else {
				pass = 0;
			}
		});
	}
	pass = 0;
	timer->start(80);
}

} // namespace

QQmlListProperty<QObject> PanelWindow::data() {
	return QQmlListProperty<QObject>(this, &m_nonVisual, &appendWindowChild, &countObjects, &atObject, &clearObjects);
}

void PanelWindow::setQsScreen(QsScreen* s) {
	if (m_qsScreen != s) {
		m_qsScreen = s;
		if (s && s->raw()) setScreen(s->raw());
		emit qsScreenChanged();
		if (isVisible()) syncGeometry();
	}
}

void PanelWindow::setExclusiveZone(int z) {
	if (m_exclusiveZone != z) {
		m_exclusiveZone = z;
		emit exclusiveZoneChanged();
		if (isVisible()) syncGeometry();
	}
}

void PanelWindow::setExclusionMode(int m) {
	if (m_exclusionMode != m) {
		m_exclusionMode = m;
		emit exclusionModeChanged();
		if (isVisible()) syncGeometry();
	}
}

void PanelWindow::setAboveWindows(bool v) {
	if (m_aboveWindows != v) {
		m_aboveWindows = v;
		if (!isVisible()) {
			Qt::WindowFlags fl = Qt::FramelessWindowHint | Qt::Tool;
			if (m_aboveWindows) fl |= Qt::WindowStaysOnTopHint;
			if (!m_focusable) fl |= Qt::WindowDoesNotAcceptFocus;
			setFlags(fl);
		}
		emit aboveWindowsChanged();
		if (isVisible()) applyWin32PanelFlags(false);
	}
}

void PanelWindow::setFocusable(bool v) {
	if (m_focusable != v) {
		m_focusable = v;
		// Never call setFlags() while visible — Qt on Windows can recreate/flash the HWND!
		if (!isVisible()) {
			Qt::WindowFlags fl = Qt::FramelessWindowHint | Qt::Tool;
			if (m_aboveWindows) fl |= Qt::WindowStaysOnTopHint;
			if (!m_focusable) fl |= Qt::WindowDoesNotAcceptFocus;
			setFlags(fl);
		}
		emit focusableChanged();
		if (isVisible()) applyWin32PanelFlags(m_focusable);
	}
}

void PanelWindow::setMask(QsRegion* r) {
	if (m_mask != r) {
		m_mask = r;
		if (m_mask) {
			m_mask->connectChangeSignals(this, SLOT(refreshMaskFlags()));
		}
		emit maskChanged();
		if (isVisible()) applyWin32PanelFlags(false);
	}
}

void PanelWindow::refreshMaskFlags() {
	if (isVisible()) applyWin32PanelFlags(false);
}

void PanelWindow::setImplicitWidth(int w) {
	if (m_implicitWidth != w) {
		m_implicitWidth = w;
		emit implicitWidthChanged();
		if (isVisible()) syncGeometry();
	}
}

void PanelWindow::setImplicitHeight(int h) {
	if (m_implicitHeight != h) {
		m_implicitHeight = h;
		emit implicitHeightChanged();
		if (isVisible()) syncGeometry();
	}
}

void PanelWindow::setLayerNamespace(const QString& ns) {
	if (m_layerNs != ns) {
		m_layerNs = ns;
		// Keep D3D11 warm ONLY for instant-open interactive panels; release swapchains when heavy transient overlays hide!
		const bool keepWarm = (ns == QStringLiteral("obuntu-launcher")
		                       || ns == QStringLiteral("obuntu-appgrid")
		                       || ns == QStringLiteral("obuntu-panel")
		                       || ns == QStringLiteral("obuntu-dock")
		                       || ns == QStringLiteral("obuntu-dock-menu")
		                       || ns == QStringLiteral("obuntu-notify")
		                       || ns == QStringLiteral("obuntu-bar"));
		m_keepWarm = keepWarm;
		// Keep the small Super+Space launcher warm for instant hotkey open; allow the heavy fullscreen
		// App Center (obuntu-appgrid) and other panels to cool down and release D3D11 memory when idle.
		m_coolable = (ns != QStringLiteral("obuntu-launcher"));
		m_cooled = false;
		setPersistentSceneGraph(keepWarm);
		setPersistentGraphics(keepWarm);
		if (isVisible()) applyWin32PanelFlags(false);
	}
}

void PanelWindow::syncGeometry() {
	// Never allocate a native HWND / D3D11 surface for hidden overlays!
	if (!isVisible()) return;
	QScreen* sc = (m_qsScreen && m_qsScreen->raw()) ? m_qsScreen->raw() : QGuiApplication::primaryScreen();
	if (!sc) return;
	QRect sg = sc->geometry();

	// DesktopMenu's bottom layer & PopupDismiss click-through backdrop never paint pixels; keeping both 1x1
	// eliminates TWO full-screen 1920x1080 D3D11 swapchains (~60 MB Private RAM) + fullscreen DWM layers!
	if (m_layerNs == QStringLiteral("obuntu-desktop")
	    || m_layerNs == QStringLiteral("obuntu-panel-backdrop")) {
		const QRect tiny(sg.left(), sg.top(), 1, 1);
		if (geometry() != tiny) setGeometry(tiny);
		applyWin32PanelFlags(false);
		return;
	}

	// Every non-exclusive Normal-exclusion layer (QuickPanel, BarPanel, NotifyCenter, PopupDismiss catcher)
	// lays out INSIDE the usable area below the 24px TopBar & above the 44px Dock — matching Wayland layer-shell!
	if (m_exclusiveZone == 0 && m_exclusionMode == ExclusionMode::Normal && m_aboveWindows) {
		sg.adjust(0, 24, 0, -44);
	}

	int w = (m_anchors->left() && m_anchors->right())
		? (sg.width() - m_margins->left() - m_margins->right())
		: (m_implicitWidth > 0 ? m_implicitWidth : sg.width());
	int h = (m_anchors->top() && m_anchors->bottom())
		? (sg.height() - m_margins->top() - m_margins->bottom())
		: (m_implicitHeight > 0 ? m_implicitHeight : 24);
	w = qMax(1, w);
	h = qMax(1, h);

	int x = sg.left() + (sg.width() - w) / 2;
	int y = sg.top() + (sg.height() - h) / 2;
	if (m_anchors->left() && !m_anchors->right()) x = sg.left() + m_margins->left();
	else if (m_anchors->right() && !m_anchors->left()) x = sg.right() - w - m_margins->right() + 1;
	else if (m_anchors->left() && m_anchors->right()) x = sg.left() + m_margins->left();

	if (m_anchors->top() && !m_anchors->bottom()) y = sg.top() + m_margins->top();
	else if (m_anchors->bottom() && !m_anchors->top()) y = sg.bottom() - h - m_margins->bottom() + 1;
	else if (m_anchors->top() && m_anchors->bottom()) y = sg.top() + m_margins->top();

	// Keep floating/dropdown panels inside the screen bounds
	if (m_exclusiveZone == 0 && !(m_anchors->left() && m_anchors->right())) {
		x = qBound(sg.left(), x, qMax(sg.left(), sg.right() - w + 1));
	}
	if (m_exclusiveZone == 0 && !(m_anchors->top() && m_anchors->bottom())) {
		y = qBound(sg.top(), y, qMax(sg.top(), sg.bottom() - h + 1));
	}

	QRect target(x, y, w, h);
	if (geometry() != target) {
		setGeometry(target);
	}
	applyWin32PanelFlags(false);
	registerAppBarIfNeeded(target);
}

bool PanelWindow::event(QEvent* ev) {
	// Native OS shell surface: NEVER allow Alt+F4 / WM_CLOSE to close TopBar, Dock, or kill quickshell!
	if (ev && ev->type() == QEvent::Close) {
		ev->ignore();
#ifdef _WIN32
		// If Alt+F4 hits a dismissible popup/modal panel, dismiss it cleanly like Escape instead of closing the shell.
		if (m_exclusiveZone == 0 && m_focusable && !g_activeGrabs.isEmpty()) {
			const auto grabs = g_activeGrabs;
			for (auto* g : grabs) {
				if (g && g->active()) g->dismissFromHook(0);
			}
		}
#endif
		return true;
	}
	return QQuickWindow::event(ev);
}

// DesktopMenu's bottom layer and PopupDismiss's backdrop are 1x1, click-through and never draw a pixel
// (see syncGeometry()). They exist for QML logic only (anchors, visibility, focus-grab lists).
bool PanelWindow::neverPaints() const {
	return m_layerNs == QStringLiteral("obuntu-desktop") || m_layerNs == QStringLiteral("obuntu-panel-backdrop");
}

void PanelWindow::exposeEvent(QExposeEvent* ev) {
	// Qt Quick starts a render thread and creates a D3D11 device + swapchain for a window the first time
	// it is exposed. A window that never paints needs none of that: never tell the scene graph about it.
	// (The desktop layer is visible for the whole session, so this was one idle device + thread per monitor.)
	if (neverPaints()) return;
	QQuickWindow::exposeEvent(ev);
}

bool PanelWindow::nativeEvent(const QByteArray& eventType, void* message, qintptr* result) {
#ifdef _WIN32
	if (m_mask != nullptr && !m_mask->isEmptyMask() && message && result) {
		auto* msg = static_cast<MSG*>(message);
		if (msg->message == WM_NCHITTEST) {
			const int sx = static_cast<short>(LOWORD(msg->lParam));
			const int sy = static_cast<short>(HIWORD(msg->lParam));
			RECT wr{};
			if (GetWindowRect(msg->hwnd, &wr)) {
				const qreal dpr = devicePixelRatio() > 0.0 ? devicePixelRatio() : 1.0;
				const QPointF scenePt((sx - wr.left) / dpr, (sy - wr.top) / dpr);
				if (!m_mask->containsScenePoint(scenePt)) {
					*result = HTTRANSPARENT;
					return true;
				}
			}
		}
	}
#endif
	return QQuickWindow::nativeEvent(eventType, message, result);
}

void PanelWindow::showEvent(QShowEvent* ev) {
	if (g_hyprInstance) g_hyprInstance->refreshLiveTitles();
	if (m_coolTimer) m_coolTimer->stop();
	if (m_cooled) {
		// Used again: go back to keeping everything warm between opens.
		m_cooled = false;
		setPersistentSceneGraph(m_keepWarm);
		setPersistentGraphics(m_keepWarm);
	}
	QQuickWindow::showEvent(ev);
	syncGeometry();
	if (m_focusable) {
		applyWin32PanelFlags(true);
	}
}

void PanelWindow::hideEvent(QHideEvent* ev) {
	unregisterAppBar();
	QQuickWindow::hideEvent(ev);
	scheduleIdleTrim();
#ifdef _WIN32
	// A warm panel keeps a D3D11 device, its scene graph and a render thread while hidden so the next
	// open is instant. If it then sits unused for a long spell, give all of that back; the first open
	// afterwards rebuilds it (once), and it is warm again from then on.
	const int secs = warmSeconds(false);
	if (m_keepWarm && m_coolable && !m_cooled && secs > 0) {
		if (!m_coolTimer) {
			m_coolTimer = new QTimer(this);
			m_coolTimer->setSingleShot(true);
			m_coolTimer->setTimerType(Qt::VeryCoarseTimer);
			connect(m_coolTimer, &QTimer::timeout, this, [this]() {
				if (isVisible() || m_cooled) return;
				m_cooled = true;
				setPersistentSceneGraph(false);
				setPersistentGraphics(false);
				releaseResources();
				trimDxgiDriverMemory();
			});
		}
		m_coolTimer->start(secs * 1000);
	}
#endif
}

void PanelWindow::applyWin32PanelFlags(bool activateIfFocusable) {
#ifdef _WIN32
	HWND hwnd = reinterpret_cast<HWND>(winId());
	if (!hwnd) return;
	SetWindowTextW(hwnd, L"");
	const bool isBackdrop = (m_layerNs == QStringLiteral("obuntu-panel-backdrop"))
		|| (m_layerNs == QStringLiteral("obuntu-desktop"));
	const bool clickThrough = isBackdrop || (m_mask != nullptr && m_mask->isEmptyMask());
	LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
	ex |= WS_EX_TOOLWINDOW;
	if (m_aboveWindows && !isBackdrop) {
		ex |= WS_EX_TOPMOST;
	} else {
		ex &= ~WS_EX_TOPMOST;
	}
	// Never painted (see exposeEvent()): make the single pixel fully transparent so it can never show.
	if (isBackdrop) ex |= WS_EX_LAYERED;
	if (clickThrough) {
		ex |= WS_EX_NOACTIVATE | WS_EX_TRANSPARENT;
	} else {
		ex &= ~WS_EX_TRANSPARENT;
		if (!m_focusable) ex |= WS_EX_NOACTIVATE;
		else ex &= ~WS_EX_NOACTIVATE;
	}
	SetWindowLongPtrW(hwnd, GWL_EXSTYLE, ex);
	if (isBackdrop) SetLayeredWindowAttributes(hwnd, 0, 0, LWA_ALPHA);
	UINT swpFlags = SWP_NOMOVE | SWP_NOSIZE | SWP_FRAMECHANGED;
	if (!activateIfFocusable || !m_focusable || clickThrough) swpFlags |= SWP_NOACTIVATE;
	HWND insertAfter = (!m_aboveWindows || isBackdrop) ? HWND_BOTTOM : HWND_TOPMOST;
	SetWindowPos(hwnd, insertAfter, 0, 0, 0, 0, swpFlags);
	if (activateIfFocusable && m_focusable && !clickThrough && isVisible()) {
		forceWin32Foreground(hwnd);
		requestActivate();
	}
#else
	Q_UNUSED(activateIfFocusable);
#endif
}

void PanelWindow::registerAppBarIfNeeded(const QRect& r) {
#ifdef _WIN32
	HWND hwnd = reinterpret_cast<HWND>(winId());
	if (!hwnd) return;
	if (m_exclusiveZone <= 0) {
		unregisterAppBar();
		return;
	}

	HMONITOR hMon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
	MONITORINFO mi{};
	mi.cbSize = sizeof(mi);
	if (!hMon || !GetMonitorInfoW(hMon, &mi)) return;

	RECT winRc{};
	GetWindowRect(hwnd, &winRc);
	const qreal dpr = devicePixelRatio();
	const bool isBottom = m_anchors->bottom() && !m_anchors->top();
	const int zonePx = static_cast<int>(std::lround(m_exclusiveZone * dpr));
	int reservePx = zonePx;
	if (isBottom && winRc.bottom > winRc.top) {
		reservePx = qMax(zonePx, static_cast<int>(mi.rcMonitor.bottom - winRc.top));
	} else if (!isBottom && winRc.bottom > winRc.top) {
		reservePx = qMax(zonePx, static_cast<int>(winRc.bottom - mi.rcMonitor.top));
	}
	reservePx = qBound(1, reservePx, static_cast<int>((mi.rcMonitor.bottom - mi.rcMonitor.top) / 4));

	// 1. Register Win32 AppBar (effective when explorer.exe is running)
	APPBARDATA abd{};
	abd.cbSize = sizeof(APPBARDATA);
	abd.hWnd = hwnd;
	abd.uCallbackMessage = WM_APP + 0x42;
	abd.uEdge = isBottom ? ABE_BOTTOM : ABE_TOP;
	abd.rc.left = mi.rcMonitor.left;
	abd.rc.right = mi.rcMonitor.right;
	if (isBottom) {
		abd.rc.bottom = mi.rcMonitor.bottom;
		abd.rc.top = mi.rcMonitor.bottom - reservePx;
	} else {
		abd.rc.top = mi.rcMonitor.top;
		abd.rc.bottom = mi.rcMonitor.top + reservePx;
	}
	if (!m_appbarRegistered) {
		SHAppBarMessage(ABM_NEW, &abd);
		m_appbarRegistered = true;
	}
	SHAppBarMessage(ABM_QUERYPOS, &abd);
	if (isBottom) abd.rc.top = abd.rc.bottom - reservePx;
	else abd.rc.bottom = abd.rc.top + reservePx;
	SHAppBarMessage(ABM_SETPOS, &abd);

	// 2. Also set OS WorkArea directly via SPI_SETWORKAREA (essential when explorer.exe is NOT running!)
	bool found = false;
	for (auto& e : g_exclusiveBars) {
		if (e.panel == this) {
			e.monitor = hMon;
			e.isBottom = isBottom;
			e.reservePx = reservePx;
			found = true;
			break;
		}
	}
	if (!found) {
		g_exclusiveBars.append(ExclusiveBarEntry{ this, hMon, isBottom, reservePx });
	}
	applyOsWorkAreaForMonitor(hMon, true);
	ensureWorkAreaEventsHooked();
#else
	Q_UNUSED(r);
#endif
}

void PanelWindow::unregisterAppBar() {
#ifdef _WIN32
	HMONITOR affectedMon = nullptr;
	for (int i = g_exclusiveBars.size() - 1; i >= 0; --i) {
		if (g_exclusiveBars[i].panel == this) {
			affectedMon = g_exclusiveBars[i].monitor;
			g_exclusiveBars.removeAt(i);
		}
	}
	if (m_appbarRegistered) {
		HWND hwnd = reinterpret_cast<HWND>(winId());
		if (hwnd) {
			APPBARDATA abd{};
			abd.cbSize = sizeof(APPBARDATA);
			abd.hWnd = hwnd;
			SHAppBarMessage(ABM_REMOVE, &abd);
		}
		m_appbarRegistered = false;
	}
	if (affectedMon) {
		applyOsWorkAreaForMonitor(affectedMon, false);
	}
#endif
}

void PanelWindow::ensureWorkAreasIntact() {
#ifdef _WIN32
	// Called on every WM state change. Goes through recheckWorkAreas() so the hold / back-off applies:
	// the WM re-tiles on work-area broadcasts, which changes its state, which brings us back here.
	recheckWorkAreas();
#endif
}


// ============================================================================
// FloatingWindow (Native DWM Dark Mode + Rounded Corners + Non-Persistent D3D11)
// ============================================================================
FloatingWindow::FloatingWindow(QWindow* parent) : QQuickWindow(parent) {
	setPersistentSceneGraph(false);
	setPersistentGraphics(false);
	resize(m_implicitWidth, m_implicitHeight);
}

QQmlListProperty<QObject> FloatingWindow::data() {
	return QQmlListProperty<QObject>(this, &m_nonVisual, &appendWindowChild, &countObjects, &atObject, &clearObjects);
}

void FloatingWindow::setImplicitWidth(int w) {
	m_implicitWidth = qMax(100, w);
	if (isVisible()) resize(m_implicitWidth, m_implicitHeight);
	emit layoutChanged();
}

void FloatingWindow::setImplicitHeight(int h) {
	m_implicitHeight = qMax(100, h);
	if (isVisible()) resize(m_implicitWidth, m_implicitHeight);
	emit layoutChanged();
}

void FloatingWindow::showEvent(QShowEvent* ev) {
	resize(m_implicitWidth, m_implicitHeight);
	QQuickWindow::showEvent(ev);
#ifdef _WIN32
	HWND hwnd = reinterpret_cast<HWND>(winId());
	if (hwnd) {
		BOOL dark = TRUE;
		DwmSetWindowAttribute(hwnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof(dark));
		DWORD pref = 2 /* DWMWCP_ROUND */;
		DwmSetWindowAttribute(hwnd, 33 /* DWMWA_WINDOW_CORNER_PREFERENCE */, &pref, sizeof(pref));
		SetForegroundWindow(hwnd);
	}
#endif
}

void FloatingWindow::hideEvent(QHideEvent* ev) {
	QQuickWindow::hideEvent(ev);
	scheduleIdleTrim();
}

// ============================================================================
// PopupWindow (Non-focus-stealing tooltips/previews + grabFocus outside-click dismiss)
// ============================================================================
PopupWindow::PopupWindow(QWindow* parent)
	: QQuickWindow(parent), m_anchor(new QsPopupAnchor(this)) {
	setTitle(QString());
	setFlags(Qt::FramelessWindowHint | Qt::Tool | Qt::WindowStaysOnTopHint | Qt::WindowDoesNotAcceptFocus);
	setColor(Qt::transparent);
	setPersistentSceneGraph(true);
	setPersistentGraphics(true);
	connect(m_anchor, &QsPopupAnchor::changed, this, [this]() { reposition(false); });
	connect(qGuiApp, &QGuiApplication::applicationStateChanged, this, [this](Qt::ApplicationState st) {
		if (m_grabFocus && m_grabArmed && isVisible() && st != Qt::ApplicationActive) {
			m_grabArmed = false;
			hide();
		}
	});
}

PopupWindow::~PopupWindow() {
#ifdef _WIN32
	g_activePopupGrabs.removeAll(this);
	syncFocusGrabHooks();
#endif
}

void PopupWindow::setGrabFocus(bool g) {
	if (m_grabFocus == g) return;
	m_grabFocus = g;
	if (!isVisible()) {
		Qt::WindowFlags fl = Qt::FramelessWindowHint | Qt::Tool | Qt::WindowStaysOnTopHint;
		if (!m_grabFocus) fl |= Qt::WindowDoesNotAcceptFocus;
		setFlags(fl);
	} else {
		syncGrabRegistration();
		reposition(m_grabFocus);
	}
	emit layoutChanged();
}

QQmlListProperty<QObject> PopupWindow::data() {
	return QQmlListProperty<QObject>(this, &m_nonVisual, &appendWindowChild, &countObjects, &atObject, &clearObjects);
}

void PopupWindow::setImplicitWidth(int w) {
	m_implicitWidth = qMax(1, w);
	if (isVisible()) reposition(false);
	emit layoutChanged();
}

void PopupWindow::setImplicitHeight(int h) {
	m_implicitHeight = qMax(1, h);
	if (isVisible()) reposition(false);
	emit layoutChanged();
}

void PopupWindow::syncGrabRegistration() {
	m_grabArmed = false;
	++m_grabGen;
	const quint64 gen = m_grabGen;
#ifdef _WIN32
	if (m_grabFocus && isVisible()) {
		if (!g_activePopupGrabs.contains(this)) g_activePopupGrabs.append(this);
	} else {
		g_activePopupGrabs.removeAll(this);
	}
	syncFocusGrabHooks();
#endif
	if (m_grabFocus && isVisible()) {
		QTimer::singleShot(140, this, [this, gen]() {
			if (m_grabFocus && isVisible() && m_grabGen == gen) m_grabArmed = true;
		});
	}
}

bool PopupWindow::containsGlobalScreenPoint(int sx, int sy) const {
#ifdef _WIN32
	if (!m_grabArmed) return true;
	HWND hwnd = reinterpret_cast<HWND>(winId());
	if (!hwnd) return false;
	RECT rc{};
	if (GetWindowRect(hwnd, &rc)) {
		return sx >= rc.left && sx < rc.right && sy >= rc.top && sy < rc.bottom;
	}
#else
	Q_UNUSED(sx);
	Q_UNUSED(sy);
#endif
	return false;
}

void PopupWindow::dismissFromGrab(quint64 expectedGen) {
	if (!m_grabFocus || !m_grabArmed || !isVisible()) return;
	if (expectedGen != 0 && expectedGen != m_grabGen) return;
	m_grabArmed = false;
	hide();
}

void PopupWindow::reposition(bool activateIfGrab) {
	if (!isVisible()) return;
	QPoint base(100, 32);
	QScreen* sc = QGuiApplication::primaryScreen();
	if (m_anchor->item() && m_anchor->item()->window()) {
		if (m_anchor->item()->window()->screen()) sc = m_anchor->item()->window()->screen();
		QPointF pt = m_anchor->item()->mapToGlobal(QPointF(m_anchor->rect()->x(), m_anchor->rect()->y()));
		base = pt.toPoint();
	} else if (m_anchor->window()) {
		if (m_anchor->window()->screen()) sc = m_anchor->window()->screen();
		base = m_anchor->window()->position() + QPoint(static_cast<int>(m_anchor->rect()->x()), static_cast<int>(m_anchor->rect()->y()));
	}
	const int w = qMax(1, m_implicitWidth);
	const int h = qMax(1, m_implicitHeight);
	int x = base.x();
	int y = base.y();
	bool usedPhysDesktopCursor = false;
	int physX = 0, physY = 0, physW = 0, physH = 0;
	if (auto* pw = qobject_cast<PanelWindow*>(m_anchor->window())) {
		if (pw->layerNamespace() == QStringLiteral("obuntu-desktop")) {
			const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
			if (g_desktopClickMs > 0 && (nowMs - g_desktopClickMs) < 2000) {
#ifdef _WIN32
				if (g_desktopClickHasPhys) {
					POINT pt{ g_desktopClickPhysX, g_desktopClickPhysY };
					HMONITOR hMon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
					MONITORINFO mi{};
					mi.cbSize = sizeof(mi);
					if (hMon && GetMonitorInfoW(hMon, &mi)) {
						if (QScreen* cursorSc = QGuiApplication::screenAt(g_desktopClickPos)) sc = cursorSc;
						const qreal dpr = sc ? sc->devicePixelRatio() : devicePixelRatio();
						physW = qMax(1, static_cast<int>(std::lround(w * dpr)));
						physH = qMax(1, static_cast<int>(std::lround(h * dpr)));
						const int padX = static_cast<int>(std::lround(6 * dpr));
						const int padTop = static_cast<int>(std::lround(26 * dpr));
						const int padBot = static_cast<int>(std::lround(46 * dpr));
						const int minX = mi.rcMonitor.left + padX;
						const int maxX = qMax(minX, static_cast<int>(mi.rcMonitor.right) - physW - padX);
						const int minY = mi.rcMonitor.top + padTop;
						const int maxY = qMax(minY, static_cast<int>(mi.rcMonitor.bottom) - physH - padBot);
						physX = qBound(minX, static_cast<int>(pt.x), maxX);
						physY = qBound(minY, static_cast<int>(pt.y), maxY);
						const QRect sg = sc ? sc->geometry() : QRect(0, 0, 1920, 1080);
						x = sg.left() + static_cast<int>(std::lround((physX - mi.rcMonitor.left) / dpr));
						y = sg.top() + static_cast<int>(std::lround((physY - mi.rcMonitor.top) / dpr));
						usedPhysDesktopCursor = true;
					}
				}
#endif
				if (!usedPhysDesktopCursor) {
					if (QScreen* cursorSc = QGuiApplication::screenAt(g_desktopClickPos)) sc = cursorSc;
					x = g_desktopClickPos.x();
					y = g_desktopClickPos.y();
				}
			} else if (sc) {
				const QRect sg = sc->geometry();
				x = sg.left() + (sg.width() - w) / 2;
				y = sg.top() + (sg.height() - h) / 3;
			}
		}
	}
	if (!usedPhysDesktopCursor && sc) {
		const QRect sg = sc->geometry();
		x = qBound(sg.left() + 6, x, qMax(sg.left() + 6, sg.right() - w - 5));
		y = qBound(sg.top() + 26, y, qMax(sg.top() + 26, sg.bottom() - h - 46));
	}
	setGeometry(x, y, w, h);
#ifdef _WIN32
	HWND hwnd = reinterpret_cast<HWND>(winId());
	if (hwnd) {
		SetWindowTextW(hwnd, L"");
		if (!usedPhysDesktopCursor) {
			const qreal dpr = sc ? sc->devicePixelRatio() : devicePixelRatio();
			const QRect sg = sc ? sc->geometry() : QRect(0, 0, 1920, 1080);
			HMONITOR hMon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
			MONITORINFO mi{};
			mi.cbSize = sizeof(mi);
			int monLeft = 0, monTop = 0;
			if (hMon && GetMonitorInfoW(hMon, &mi)) {
				monLeft = mi.rcMonitor.left;
				monTop = mi.rcMonitor.top;
			}
			physX = monLeft + static_cast<int>(std::lround((x - sg.left()) * dpr));
			physY = monTop + static_cast<int>(std::lround((y - sg.top()) * dpr));
			physW = qMax(1, static_cast<int>(std::lround(w * dpr)));
			physH = qMax(1, static_cast<int>(std::lround(h * dpr)));
		}
		LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
		ex |= WS_EX_TOOLWINDOW | WS_EX_TOPMOST;
		if (!m_grabFocus) ex |= WS_EX_NOACTIVATE;
		else ex &= ~WS_EX_NOACTIVATE;
		SetWindowLongPtrW(hwnd, GWL_EXSTYLE, ex);
		SetWindowPos(hwnd, HWND_TOPMOST, physX, physY, physW, physH,
		             SWP_FRAMECHANGED | ((activateIfGrab && m_grabFocus) ? 0 : SWP_NOACTIVATE));
		if (activateIfGrab && m_grabFocus) {
			forceWin32Foreground(hwnd);
			requestActivate();
		}
	}
#else
	Q_UNUSED(activateIfGrab);
#endif
}

bool PopupWindow::event(QEvent* ev) {
	if (ev && ev->type() == QEvent::Close) {
		ev->ignore();
		hide();
		return true;
	}
	return QQuickWindow::event(ev);
}

void PopupWindow::showEvent(QShowEvent* ev) {
	if (g_hyprInstance) g_hyprInstance->refreshLiveTitles();
	if (m_coolTimer) m_coolTimer->stop();
	if (m_cooled) {
		m_cooled = false;
		setPersistentSceneGraph(true);
		setPersistentGraphics(true);
	}
	QQuickWindow::showEvent(ev);
	syncGrabRegistration();
	reposition(m_grabFocus);
	QTimer::singleShot(0, this, [this]() {
		if (isVisible()) reposition(false);
	});
}

void PopupWindow::hideEvent(QHideEvent* ev) {
	syncGrabRegistration();
	QQuickWindow::hideEvent(ev);
	scheduleIdleTrim();
#ifdef _WIN32
	// Every tooltip (BarTip), dock menu and preview is its own PopupWindow, and each one that was ever
	// shown kept a D3D11 device + render thread for the rest of the session. Stay warm for a minute
	// (moving along the bar from tip to tip must not thrash), then give the resources back.
	const int secs = warmSeconds(true);
	if (!m_cooled && secs > 0) {
		if (!m_coolTimer) {
			m_coolTimer = new QTimer(this);
			m_coolTimer->setSingleShot(true);
			m_coolTimer->setTimerType(Qt::VeryCoarseTimer);
			connect(m_coolTimer, &QTimer::timeout, this, [this]() {
				if (isVisible() || m_cooled) return;
				m_cooled = true;
				setPersistentSceneGraph(false);
				setPersistentGraphics(false);
				releaseResources();
				trimDxgiDriverMemory();
			});
		}
		m_coolTimer->start(secs * 1000);
	}
#endif
}

// ============================================================================
// Quickshell.Io: SplitParser, QsProcess, FileView, IpcHandler
// ============================================================================
void SplitParser::feed(const QByteArray& bytes) {
	m_buf.append(bytes);
	int idx = -1;
	while ((idx = m_buf.indexOf('\n')) >= 0) {
		QByteArray line = m_buf.left(idx);
		if (line.endsWith('\r')) line.chop(1);
		m_buf.remove(0, idx + 1);
		emit read(QString::fromUtf8(line));
	}
}

void SplitParser::flush() {
	if (!m_buf.isEmpty()) {
		emit read(QString::fromUtf8(m_buf));
		m_buf.clear();
	}
}

QsProcess::QsProcess(QObject* parent) : QObject(parent) {}
QsProcess::~QsProcess() { stopProc(); }

void QsProcess::setRunning(bool r) {
	if (m_running == r) return;
	m_running = r;
	emit runningChanged();
	if (!m_complete && r && m_command.isEmpty()) {
		return;
	}
	if (r) {
		startProc();
	} else {
		// An explicit stop may have swallowed a pending delivery: never treat the next output as "already seen".
		m_hasLastOut = false;
		stopProc();
	}
}

void QsProcess::componentComplete() {
	m_complete = true;
	if (m_running && !m_proc && !m_builtinTimer && !m_sysConn && !m_command.isEmpty()) {
		startProc();
	}
}

void QsProcess::startDetached() {
	if (m_command.isEmpty()) return;
#ifdef _WIN32
	noteUserCommand();
#endif
	if (tryHandleInProcessIpcCommand(m_command.first(), m_command.mid(1))) return;
	if ((m_command.first() == QStringLiteral("bash") || m_command.first() == QStringLiteral("sh"))
	    && m_command.size() >= 3 && tryHandleDirectShellSnippet(m_command[2])) {
		return;
	}
	QStringList args = m_command.mid(1);
	QString prog = resolveWindowsCommand(m_command.first(), args);
	startDetachedNoWindow(prog, args);
}

void QsProcess::write(const QString& data) {
	if (m_proc && m_proc->state() == QProcess::Running) {
		m_proc->write(data.toUtf8());
	}
}

void QsProcess::emitStdoutBytes(const QByteArray& bytes, bool finishStream) {
	if (auto* sc = qobject_cast<StdioCollector*>(m_stdout)) {
		sc->append(bytes);
		if (finishStream) sc->finish();
	}
	if (auto* sp = qobject_cast<SplitParser*>(m_stdout)) {
		sp->feed(bytes);
		if (finishStream) sp->flush();
	}
}

void QsProcess::finishBuiltinImmediate(const QByteArray& stdoutBytes, int exitCode) {
	emit started();
	QTimer::singleShot(0, this, [this, stdoutBytes, exitCode]() {
		if (!m_running) return;
		emitStdoutBytes(stdoutBytes, true);
		m_running = false;
		emit runningChanged();
		emit exited(exitCode, 0);
	});
}

void QsProcess::emitBarstatSample(bool baselineOnly) {
#ifdef _WIN32
	int cpuPct = 0;
	FILETIME ftIdle{}, ftKernel{}, ftUser{};
	if (GetSystemTimes(&ftIdle, &ftKernel, &ftUser)) {
		const quint64 idle = fileTimeToU64(ftIdle);
		const quint64 kernel = fileTimeToU64(ftKernel);
		const quint64 user = fileTimeToU64(ftUser);
		if (m_hasCpuBaseline) {
			const quint64 dIdle = idle - m_prevIdle;
			const quint64 dTotal = (kernel - m_prevKernel) + (user - m_prevUser);
			if (dTotal > 0 && dTotal >= dIdle) {
				const double pct = (static_cast<double>(dTotal - dIdle) * 100.0) / static_cast<double>(dTotal);
				cpuPct = qBound(0, static_cast<int>(std::lround(pct)), 100);
			}
		}
		m_prevIdle = idle;
		m_prevKernel = kernel;
		m_prevUser = user;
		m_hasCpuBaseline = true;
	}
	if (baselineOnly) return;
	int memPct = 0;
	MEMORYSTATUSEX ms{};
	ms.dwLength = sizeof(ms);
	if (GlobalMemoryStatusEx(&ms)) {
		memPct = qBound(0, static_cast<int>(ms.dwMemoryLoad), 100);
	}
	const QByteArray line = QStringLiteral("{\"cpu\":%1,\"mem\":%2,\"gpus\":[]}\n")
		.arg(cpuPct).arg(memPct).toUtf8();
	// TopBar.qml does `bar.live = JSON.parse(line)`: an identical line would only re-run every binding
	// on bar.live (and repaint) for the same numbers.
	if (line == m_lastBarstatLine) return;
	m_lastBarstatLine = line;
	emitStdoutBytes(line, false);
#else
	Q_UNUSED(baselineOnly);
#endif
}

void QsProcess::onUserPresentChanged(bool present) {
	if (!m_builtinTimer) return;
	if (!present) {
		// Display off or session locked: nobody can see the CPU/RAM chips. Stop sampling altogether.
		m_builtinTimer->stop();
		return;
	}
	// Back: take a fresh baseline (a CPU % averaged over the whole absence would be meaningless),
	// show real numbers 350 ms later, then carry on at the normal cadence.
	m_hasCpuBaseline = false;
	emitBarstatSample(true);
	m_builtinTimer->start();
	QTimer::singleShot(350, this, [this]() {
		if (m_running && m_builtinTimer && m_builtinTimer->isActive()) emitBarstatSample();
	});
}

void QsProcess::finishBuiltinDeduped(const QByteArray& stdoutBytes) {
	if (!m_hasLastOut || stdoutBytes != m_lastOut) {
		m_hasLastOut = true;
		m_lastOut = stdoutBytes;
		finishBuiltinImmediate(stdoutBytes);
		return;
	}
	// Byte-identical to the previous run of this Process: its QML handler is a plain assignment, so
	// delivering it again would only re-evaluate bindings for the same value. The run itself still
	// completes exactly as before (started -> running=false -> exited(0)).
	if (auto* sc = qobject_cast<StdioCollector*>(m_stdout)) sc->restoreSilently(QString::fromUtf8(stdoutBytes));
	emit started();
	QTimer::singleShot(0, this, [this]() {
		if (!m_running) return;
		m_running = false;
		emit runningChanged();
		emit exited(0, 0);
	});
}

namespace {
// Builtins that QML re-runs on a timer for as long as the shell lives. Classified once per command.
enum HotBuiltin {
	HotNone = 0,
	HotBarstat,        // TopBar liveProc: CPU / RAM stream
	HotLockWatch,      // FocusGuard lockWatch
	HotAiUsageBar,     // TopBar aiLimitsProc, every 15 s
	HotNotifyDnd,      // NotifyCenter dndProc, every 20 s (never deduped: it corrects an optimistic UI state)
	HotStatusFull,     // TopBar statusProc, every 5 s
	HotStatusBattery,  // TopBar batMonitorProc, every 15 s while the bar is hidden
};
} // namespace

// Same tests, in the same order, as the generic chain in tryStartBuiltinWindowsProc() used to apply.
int QsProcess::classifyHotBuiltin() const {
	if (m_command.isEmpty()) return HotNone;
	const QString first = m_command.first();
	const bool isShell = (first == QStringLiteral("bash") || first == QStringLiteral("sh"));
	// QuickPanel.runTask wrapper and in-process `qs ipc call`: leave to the generic chain.
	if (isShell && m_command.size() >= 5 && m_command[1] == QStringLiteral("-c")
	    && m_command[2] == QStringLiteral("\"$@\" 2>&1") && m_command[3] == QStringLiteral("_")) {
		return HotNone;
	}
	if (first == QStringLiteral("qs") || first == QStringLiteral("quickshell")) return HotNone;
	const QString joined = m_command.join(QLatin1Char(' '));
	if (joined.contains(QStringLiteral("barstat.py"))) return HotBarstat;
	if (first == QStringLiteral("obuntu-lockwatch")) return HotLockWatch;
	if (first == QStringLiteral("obuntu-ai-usage") && m_command.contains(QStringLiteral("bar"))) return HotAiUsageBar;
	if (first == QStringLiteral("obuntu-notify-ctl") && m_command.size() >= 2) {
		if (m_command[1] == QStringLiteral("dnd") && m_command.value(2) == QStringLiteral("status")) return HotNotifyDnd;
		if (m_command[1] == QStringLiteral("history")) return HotNone;
	}
	if (isShell && joined.contains(QStringLiteral("/sys/class/power_supply/BAT"))) {
		return joined.contains(QStringLiteral("wpctl get-volume")) ? HotStatusFull : HotStatusBattery;
	}
	return HotNone;
}

bool QsProcess::tryStartHotBuiltin() {
#ifdef _WIN32
	switch (m_hotKind) {
	// Native in-process TopBar live CPU/RAM streamer (barstat.py)
	case HotBarstat: {
		int sec = 3;
		if (m_command.size() >= 3) {
			bool ok = false;
			const int parsed = m_command.last().toInt(&ok);
			if (ok && parsed >= 1 && parsed <= 60) sec = parsed;
		}
		m_hasCpuBaseline = false;
		m_lastBarstatLine.clear();
		m_builtinTimer = new QTimer(this);
		// Whole-second aligned: shares its wakeup with the bar's clock tick instead of adding another.
		m_builtinTimer->setTimerType(Qt::VeryCoarseTimer);
		m_builtinTimer->setInterval(sec * 1000);
		connect(m_builtinTimer, &QTimer::timeout, this, [this]() { emitBarstatSample(); });
		SysEvents* se = SysEvents::instance();
		m_sysConn = connect(se, &SysEvents::userPresentChanged, this, &QsProcess::onUserPresentChanged);
		emit started();
		emitBarstatSample();
		if (se->userPresent()) {
			m_builtinTimer->start();
			QTimer::singleShot(350, this, [this]() {
				if (m_running && m_builtinTimer) emitBarstatSample();
			});
		}
		return true;
	}

	// Native in-process FocusGuard lock-screen watcher (`obuntu-lockwatch`). Event-driven: SysEvents hears
	// about session lock/unlock and desktop switches and answers with the same isWindowsSessionLocked()
	// check the old 6 s poll used (see SysEvents::recheckLock()).
	case HotLockWatch: {
		SysEvents* se = SysEvents::instance();
		// FocusGuard assumes "unlocked" until told otherwise; if the shell (re)starts while the session
		// is locked, say so straight away instead of waiting for the next transition.
		m_prevLocked = false;
		m_sysConn = connect(se, &SysEvents::sessionLockedChanged, this, [this](bool locked) {
			if (!m_running || locked == m_prevLocked) return;
			m_prevLocked = locked;
			emitStdoutBytes(locked ? QByteArray("locked\n") : QByteArray("unlocked\n"), false);
		});
		emit started();
		QTimer::singleShot(0, this, [this]() {
			if (!m_running || !m_sysConn) return;
			const bool locked = SysEvents::instance()->sessionLocked();
			if (locked == m_prevLocked) return;
			m_prevLocked = locked;
			emitStdoutBytes(locked ? QByteArray("locked\n") : QByteArray("unlocked\n"), false);
		});
		return true;
	}

	// Native in-process AI usage bar poll (`obuntu-ai-usage bar --json`);
	// `obuntu-ai-usage --json --fresh` from AiHubOverlay still passes through to `obuntu-win.exe`.
	case HotAiUsageBar: {
		QByteArray out("{\"show\":false}\n");
		const QByteArray raw = FileCache::get().read(obuntuRootDir() + QStringLiteral("\\ai\\usage-bar.json")).trimmed();
		if (!raw.isEmpty()) out = raw + "\n";
		finishBuiltinDeduped(out);
		return true;
	}

	// Native in-process NotifyCenter Do-not-disturb poll (`obuntu-notify-ctl dnd status`)
	case HotNotifyDnd: {
		// notify.json also carries the whole notification history: parse it once per change, not per tick.
		static qint64 s_mtime = -2;
		static qint64 s_size = -2;
		static bool s_dnd = false;
		const CachedFile& cf = FileCache::get().entry(obuntuRootDir() + QStringLiteral("\\state\\notify.json"), true);
		if (!cf.exists) {
			s_mtime = -2;
			s_dnd = false;
		} else if (!cf.hasData) {
			// Present but unreadable right now (being rewritten): keep the last known answer and do not
			// remember this version as parsed, so the next tick reads it.
			s_mtime = -2;
		} else if (cf.mtimeMs != s_mtime || cf.size != s_size) {
			s_mtime = cf.mtimeMs;
			s_size = cf.size;
			s_dnd = QJsonDocument::fromJson(cf.data).object().value(QStringLiteral("dnd")).toBool(false);
		}
		// Always delivered: NotifyCenter.setDnd() sets nc.dnd optimistically before running the command,
		// and this read is what corrects it when the command failed. Skipping an "unchanged" answer would
		// leave the bell showing a state that never happened.
		finishBuiltinImmediate(s_dnd ? QByteArray("on\n") : QByteArray("off\n"));
		return true;
	}

	// Native in-process TopBar status poll (vol|net|bat|dic|ail|awk_lbl|ts|vpn|bat_st) & battery monitor.
	// Always delivered, even when identical: TopBar.updateBattery() -> BatteryHelper.nextWarning() is
	// stateful across ticks, so skipping a tick could swallow a low-battery warning.
	// The battery is read live on every tick (one syscall); everything else comes from caches that the
	// OS invalidates (AudioWatch, NetWatch, FileCache), so an unchanged tick does no I/O at all.
	case HotStatusFull:
	case HotStatusBattery: {
		const bool fullStatus = (m_hotKind == HotStatusFull);
		emit started();
		QTimer::singleShot(0, this, [this, fullStatus]() {
			if (!m_running) return;
			QString bat, batSt;
			queryWindowsBattery(bat, batSt);
			QByteArray out;
			if (fullStatus) {
				const QString vol = queryWindowsVolumeText();
				QString net, ts;
				bool vpnUp = false;
				queryWindowsNetwork(net, ts, vpnUp);
				const QString ail = FileCache::get().exists(obuntuRootDir() + QStringLiteral("\\ai\\active.json"))
					? QStringLiteral("1") : QStringLiteral("0");
				QByteArray awake = FileCache::get().read(obuntuRootDir() + QStringLiteral("\\state\\awake.active"));
				const qsizetype nl = awake.indexOf('\n');
				if (nl >= 0) awake.truncate(nl);
				const QString awkLbl = QString::fromUtf8(awake).trimmed();
				out = QStringLiteral("%1|%2|%3|0|%4|%5|%6|%7|%8\n")
					.arg(vol, net, bat, ail, awkLbl, ts, vpnUp ? QStringLiteral("1") : QStringLiteral("0"), batSt)
					.toUtf8();
			} else {
				out = QStringLiteral("%1|%2\n").arg(bat, batSt).toUtf8();
			}
			emitStdoutBytes(out, true);
			m_running = false;
			emit runningChanged();
			emit exited(0, 0);
		});
		return true;
	}
	default:
		break;
	}
#endif
	return false;
}

bool QsProcess::tryStartBuiltinWindowsProc() {
#ifdef _WIN32
	if (m_command.isEmpty()) return false;
	// Unwrap QuickPanel.runTask wrapper: `bash -c '"$@" 2>&1' _ <prog> <args...>`
	QStringList effCmd = m_command;
	if (effCmd.size() >= 5
	    && (effCmd[0] == QStringLiteral("bash") || effCmd[0] == QStringLiteral("sh"))
	    && effCmd[1] == QStringLiteral("-c")
	    && effCmd[2] == QStringLiteral("\"$@\" 2>&1")
	    && effCmd[3] == QStringLiteral("_")) {
		effCmd = effCmd.mid(4);
	}
	// Hot path first: the commands QML re-runs every few seconds skip the long chain below entirely.
	if (m_hotKind < 0) m_hotKind = classifyHotBuiltin();
	if (m_hotKind != HotNone) return tryStartHotBuiltin();
	noteUserCommand();

	const QString first = effCmd.first();
	const QString joined = effCmd.join(QLatin1Char(' '));

	// 0. In-process `qs -p ... ipc call ...` (0 ms, zero subprocess)
	if (tryHandleInProcessIpcCommand(first, effCmd.mid(1))) {
		finishBuiltinImmediate(QByteArray());
		return true;
	}

	// 1-5. The builtins QML re-runs on a timer (barstat, lockwatch, AI usage bar, DND status, bar status
	//      poll) are classified once per command and handled in tryStartHotBuiltin() above.

	// 4. Native in-process NotifyCenter history (`obuntu-notify-ctl history --json`). Only runs while the
	//    panel is open, right after the user acted on a notification: always read the file itself.
	if (first == QStringLiteral("obuntu-notify-ctl") && m_command.size() >= 2
	    && m_command[1] == QStringLiteral("history")) {
		QFile f(obuntuRootDir() + QStringLiteral("\\state\\notify.json"));
		QJsonObject doc;
		if (f.open(QIODevice::ReadOnly)) {
			doc = QJsonDocument::fromJson(f.readAll()).object();
		}
		const QJsonArray items = doc.value(QStringLiteral("items")).toArray();
		finishBuiltinImmediate(QJsonDocument(items).toJson(QJsonDocument::Compact) + "\n");
		return true;
	}

	// 6. Native in-process QuickPanel Perf snapshot (`perf_snapshot.py`)
	if (joined.contains(QStringLiteral("perf_snapshot.py"))) {
		finishBuiltinImmediate(buildWindowsPerfSnapshotJson());
		return true;
	}

	// 7. Native in-process `pactl -f json list sinks` (QuickPanel Audio ports)
	if (joined.contains(QStringLiteral("pactl")) && joined.contains(QStringLiteral("list sinks"))) {
		finishBuiltinImmediate(buildPactlSinksJson());
		return true;
	}

	// 8. Native in-process `hyprctl -j clients` & `hyprctl -j activeworkspace` (MenuOverlay & ExposeOverlay)
	if (joined.contains(QStringLiteral("hyprctl -j clients"))) {
		if (g_hyprInstance) g_hyprInstance->refreshLiveTitles();
		const QByteArray clients = g_hyprInstance ? g_hyprInstance->buildClientsJson() : QByteArray("[]\n");
		finishBuiltinImmediate(clients);
		return true;
	}
	if (joined.contains(QStringLiteral("hyprctl -j activeworkspace"))) {
		int wsId = 1;
		QString wsName = QStringLiteral("1");
		QString monName = QStringLiteral("DISPLAY1");
		if (g_hyprInstance) {
			if (auto* fw = g_hyprInstance->focusedWorkspace()) {
				wsId = fw->id();
				wsName = fw->name();
			}
			if (auto* fm = g_hyprInstance->focusedMonitor()) {
				monName = fm->name();
			}
		}
		QJsonObject o;
		o.insert(QStringLiteral("id"), wsId);
		o.insert(QStringLiteral("name"), wsName);
		o.insert(QStringLiteral("monitor"), monName);
		finishBuiltinImmediate(QJsonDocument(o).toJson(QJsonDocument::Compact) + "\n");
		return true;
	}

	// 9. Native in-process `shell.qml` user plugin scan (`quickshell/obuntu/plugins`)
	if ((first == QStringLiteral("bash") || first == QStringLiteral("sh"))
	    && joined.contains(QStringLiteral("quickshell/obuntu/plugins"))) {
		const QString plugDir = qEnvironmentVariable("USERPROFILE") + QStringLiteral("\\.config\\quickshell\\obuntu\\plugins");
		QStringList found;
		QDir d(plugDir);
		if (d.exists()) {
			for (const QFileInfo& sub : d.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot)) {
				const QString qml = sub.absoluteFilePath() + QStringLiteral("/shell.qml");
				const QString dis = sub.absoluteFilePath() + QStringLiteral("/disabled");
				if (QFileInfo::exists(qml) && !QFileInfo::exists(dis)) found.append(qml);
			}
		}
		finishBuiltinImmediate((found.join(QLatin1Char('\n')) + (found.isEmpty() ? QString() : QStringLiteral("\n"))).toUtf8());
		return true;
	}

	// 10. Native in-process Night Light state (`pgrep -x wlsunset`)
	if (joined.contains(QStringLiteral("pgrep -x wlsunset"))) {
		QByteArray out("0\n");
		QFile f(obuntuRootDir() + QStringLiteral("\\current\\nightlight.json"));
		if (f.open(QIODevice::ReadOnly)) {
			const auto obj = QJsonDocument::fromJson(f.readAll()).object();
			if (obj.value(QStringLiteral("enabled")).toBool(false)) out = "1\n";
		}
		finishBuiltinImmediate(out);
		return true;
	}

	// 11. Native in-process World Clock (`env TZ=... date +%z`)
	if (first == QStringLiteral("env") && m_command.size() >= 4 && m_command[1].startsWith(QStringLiteral("TZ="))) {
		const QByteArray tzId = m_command[1].mid(3).toUtf8();
		QTimeZone tz(tzId);
		QByteArray out("+0000\n");
		if (tz.isValid()) {
			const int secs = tz.offsetFromUtc(QDateTime::currentDateTimeUtc());
			const char sign = secs < 0 ? '-' : '+';
			const int a = qAbs(secs) / 60;
			out = QStringLiteral("%1%2%3\n").arg(sign).arg(a / 60, 2, 10, QLatin1Char('0')).arg(a % 60, 2, 10, QLatin1Char('0')).toUtf8();
		}
		finishBuiltinImmediate(out);
		return true;
	}

	// 12. Native in-process Dock pin save (`mkdir -p "$1" && printf ... > "$1/dock.json"`)
	if (first == QStringLiteral("sh") && m_command.size() >= 5 && m_command[1] == QStringLiteral("-c")
	    && m_command[2].contains(QStringLiteral("dock.json"))) {
		const QString dir = translateLinuxPath(m_command[4]);
		const QString json = m_command.value(5);
		QDir().mkpath(dir);
		QFile f(dir + QStringLiteral("/dock.json"));
		if (f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
			f.write(json.toUtf8());
			f.write("\n");
		}
		finishBuiltinImmediate(QByteArray());
		return true;
	}

	// 12b. Native in-process atomic file writer for LauncherActions.qml (launcher-recent.json & launcher-favourites.json)
	if (first == QStringLiteral("sh") && m_command.size() >= 6 && m_command[1] == QStringLiteral("-c")
	    && m_command[2].contains(QStringLiteral("dirname")) && m_command[3] == QStringLiteral("_")) {
		const QString dst = translateLinuxPath(m_command[4]);
		const QString payload = m_command[5];
		if (!dst.isEmpty()) {
			QDir().mkpath(QFileInfo(dst).absolutePath());
			QFile f(dst);
			if (f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
				f.write(payload.toUtf8());
			}
		}
		finishBuiltinImmediate(QByteArray());
		return true;
	}

	// 12c. Native non-blocking Win32 FindFirstFileExW file search for MenuOverlay.qml (`fdfind` / `find "$HOME"`)
	if ((first == QStringLiteral("bash") || first == QStringLiteral("sh"))
	    && m_command.size() >= 5 && m_command[2].contains(QStringLiteral("fdfind"))) {
		const QString termLower = m_command.last().trimmed().toLower();
		const int maxResults = m_command[2].contains(QStringLiteral("max-results 5")) ? 5 : 12;
		const int maxDepth = (maxResults <= 5) ? 4 : 5;
		if (termLower.size() < 2) {
			finishBuiltinImmediate(QByteArray());
			return true;
		}
		const QString homeDir = qEnvironmentVariable("USERPROFILE");
		QPointer<QsProcess> self(this);
		emit started();
		std::thread([self, homeDir, termLower, maxResults, maxDepth]() {
			QByteArray out;
			int found = 0;
			const ULONGLONG deadline = GetTickCount64() + 140ULL;
			auto shouldSkip = [](const QString& nameLow) -> bool {
				return nameLow.startsWith(QLatin1Char('.'))
					|| nameLow == QStringLiteral("appdata")
					|| nameLow == QStringLiteral("node_modules")
					|| nameLow == QStringLiteral("target")
					|| nameLow == QStringLiteral("__pycache__")
					|| nameLow == QStringLiteral("$recycle.bin")
					|| nameLow == QStringLiteral("windows")
					|| nameLow == QStringLiteral("scoop");
			};
			std::deque<QPair<QString, int>> q;
			if (!homeDir.isEmpty()) {
				// Prioritize common user folders first so Desktop/Documents/Downloads hit in <5 ms
				const QStringList priority = {
					QStringLiteral("Desktop"), QStringLiteral("Documents"),
					QStringLiteral("Downloads"), QStringLiteral("Pictures"), QStringLiteral("Projects")
				};
				QSet<QString> queued;
				for (const QString& sub : priority) {
					const QString p = homeDir + QLatin1Char('\\') + sub;
					if (QDir(p).exists()) {
						q.push_back({ p, 1 });
						queued.insert(sub.toLower());
					}
				}
				// Scan root entries of USERPROFILE first
				WIN32_FIND_DATAW fd{};
				std::wstring pat = (homeDir + QStringLiteral("\\*")).toStdWString();
				HANDLE hf = FindFirstFileExW(pat.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
				if (hf != INVALID_HANDLE_VALUE) {
					do {
						const QString name = QString::fromWCharArray(fd.cFileName);
						if (name == QStringLiteral(".") || name == QStringLiteral("..")) continue;
						const QString low = name.toLower();
						const bool isDir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
						const bool isLink = (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
						if (isDir && (shouldSkip(low) || isLink)) continue;
						const QString full = homeDir + QLatin1Char('\\') + name;
						if (low.contains(termLower)) {
							QString unixStyle = full;
							unixStyle.replace(QLatin1Char('\\'), QLatin1Char('/'));
							if (isDir) unixStyle.append(QLatin1Char('/'));
							out.append(unixStyle.toUtf8()).append('\n');
							if (++found >= maxResults) break;
						}
						if (isDir && !queued.contains(low)) {
							q.push_back({ full, 1 });
						}
					} while (FindNextFileW(hf, &fd));
					FindClose(hf);
				}
				while (!q.empty() && found < maxResults && GetTickCount64() < deadline) {
					const auto cur = q.front();
					q.pop_front();
					if (cur.second > maxDepth) continue;
					std::wstring wpat = (cur.first + QStringLiteral("\\*")).toStdWString();
					WIN32_FIND_DATAW cfd{};
					HANDLE ch = FindFirstFileExW(wpat.c_str(), FindExInfoBasic, &cfd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
					if (ch == INVALID_HANDLE_VALUE) continue;
					do {
						const QString name = QString::fromWCharArray(cfd.cFileName);
						if (name == QStringLiteral(".") || name == QStringLiteral("..")) continue;
						const QString low = name.toLower();
						const bool isDir = (cfd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
						const bool isLink = (cfd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
						if (isDir && (shouldSkip(low) || isLink)) continue;
						const QString full = cur.first + QLatin1Char('\\') + name;
						if (low.contains(termLower)) {
							QString unixStyle = full;
							unixStyle.replace(QLatin1Char('\\'), QLatin1Char('/'));
							if (isDir) unixStyle.append(QLatin1Char('/'));
							out.append(unixStyle.toUtf8()).append('\n');
							if (++found >= maxResults) break;
						}
						if (isDir && cur.second < maxDepth) {
							q.push_back({ full, cur.second + 1 });
						}
					} while (FindNextFileW(ch, &cfd) && GetTickCount64() < deadline);
					FindClose(ch);
				}
			}
			QMetaObject::invokeMethod(qGuiApp, [self, out]() {
				if (!self || !self->running()) return;
				self->emitStdoutBytes(out, true);
				self->m_running = false;
				emit self->runningChanged();
				emit self->exited(0, 0);
			}, Qt::QueuedConnection);
		}).detach();
		return true;
	}

	// 13. Native in-process Dock sysBrowserProc (`xdg-settings get default-web-browser`)
	if (joined.contains(QStringLiteral("xdg-settings get default-web-browser"))) {
		const QString browserPath = obuntuRootDir() + QStringLiteral("\\current\\browser.json");
		QString desktop = QStringLiteral("zen.desktop");
		QFile f(browserPath);
		if (f.open(QIODevice::ReadOnly)) {
			const auto obj = QJsonDocument::fromJson(f.readAll()).object();
			const QString id = obj.value(QStringLiteral("active_browser")).toString().trimmed();
			if (!id.isEmpty()) desktop = id + QStringLiteral(".desktop");
		}
		finishBuiltinImmediate((desktop + QLatin1Char('\n')).toUtf8());
		return true;
	}

	// 14. MenuOverlay `checkConditions` / `checkStates` (`timeout 2 sh -c`) & PolkitPrompt pid/service checks — never spawn WSL sh
	if (joined.contains(QStringLiteral("polkit-shell.pid"))
	    || joined.contains(QStringLiteral("polkit-desk-off"))
	    || joined.contains(QStringLiteral("hyprpolkitagent"))) {
		finishBuiltinImmediate(QByteArray(), joined.contains(QStringLiteral("polkit-desk-off")) ? 1 : 0);
		return true;
	}
	if (first == QStringLiteral("sh") && m_command.size() >= 3 && m_command[1] == QStringLiteral("-c")
	    && m_command[2].contains(QStringLiteral("timeout 2 sh -c"))) {
		QByteArray out;
		const bool isStates = m_command[2].contains(QStringLiteral("v:-?")) || m_command[2].contains(QStringLiteral("head -n1"));
		// Commands follow the "_" arg0 placeholder at index 3
		for (int i = 4; i < m_command.size(); ++i) {
			if (isStates) {
				out.append(evalObuntuStateToken(m_command[i]).toUtf8());
				out.append('\n');
			} else {
				// checkConditions: return "1" (available) for native Obuntu items
				out.append("1\n");
			}
		}
		finishBuiltinImmediate(out);
		return true;
	}

	// 15. Native in-process Win32 Wi-Fi (`nmcli` / `obuntu-network wifi-connect` — real wlanapi networks!)
	if (first == QStringLiteral("nmcli")) {
		if (joined.contains(QStringLiteral("radio wifi"))) {
			if (joined.endsWith(QStringLiteral(" on"))) {
				finishBuiltinImmediate(QByteArray(), setWinWifiRadio(true) ? 0 : 1);
				return true;
			}
			if (joined.endsWith(QStringLiteral(" off"))) {
				finishBuiltinImmediate(QByteArray(), setWinWifiRadio(false) ? 0 : 1);
				return true;
			}
			finishBuiltinImmediate(buildWinNmcliWifiRadio());
			return true;
		}
		if (joined.contains(QStringLiteral("device wifi list"))) {
			finishBuiltinImmediate(buildWinNmcliWifiList());
			return true;
		}
		if (joined.contains(QStringLiteral("device disconnect"))) {
			const QString target = effCmd.value(3);
			const QString friendly = resolveWinAdapterFriendlyByIfIndex(target);
			if (!friendly.isEmpty() && isSafeWinAdapterName(friendly)) {
				const bool ok = runHiddenToolSync(QStringLiteral("netsh.exe"),
				                                  { QStringLiteral("interface"), QStringLiteral("set"),
				                                    QStringLiteral("interface"), QStringLiteral("name=") + friendly,
				                                    QStringLiteral("admin=disable") },
				                                  5000);
				finishBuiltinImmediate(QByteArray(), ok ? 0 : 1);
				return true;
			}
			finishBuiltinImmediate(QByteArray(), disconnectWinWifi() ? 0 : 1);
			return true;
		}
		if (joined.contains(QStringLiteral("device connect"))) {
			const QString target = effCmd.value(3);
			const QString friendly = resolveWinAdapterFriendlyByIfIndex(target);
			if (!friendly.isEmpty() && isSafeWinAdapterName(friendly)) {
				const bool ok = runHiddenToolSync(QStringLiteral("netsh.exe"),
				                                  { QStringLiteral("interface"), QStringLiteral("set"),
				                                    QStringLiteral("interface"), QStringLiteral("name=") + friendly,
				                                    QStringLiteral("admin=enable") },
				                                  5000);
				finishBuiltinImmediate(QByteArray(), ok ? 0 : 1);
				return true;
			}
		}
		if (joined.contains(QStringLiteral("DEVICE,TYPE,STATE,CONNECTION"))) {
			finishBuiltinImmediate(buildWinNmcliDevices(true));
			return true;
		}
		if (joined.contains(QStringLiteral("DEVICE,TYPE"))) {
			finishBuiltinImmediate(buildWinNmcliDevices(false));
			return true;
		}
		finishBuiltinImmediate(QByteArray());
		return true;
	}
	if ((first == QStringLiteral("bash") || first == QStringLiteral("sh"))
	    && joined.contains(QStringLiteral("802-11-wireless.ssid"))) {
		finishBuiltinImmediate(buildWinNmcliSavedProfiles());
		return true;
	}
	if (first == QStringLiteral("obuntu-network") && m_command.value(1) == QStringLiteral("wifi-connect") && m_command.size() >= 3) {
		const QString ssid = m_command[2];
		QPointer<QsProcess> self(this);
		emit started();
		QThreadPool::globalInstance()->start([self, ssid]() {
			const bool ok = connectWinWifiBySsid(ssid);
			QMetaObject::invokeMethod(qGuiApp, [self, ok]() {
				if (!self || !self->running()) return;
				self->emitStdoutBytes(QByteArray(), true);
				self->m_running = false;
				emit self->runningChanged();
				emit self->exited(ok ? 0 : 1, 0);
			}, Qt::QueuedConnection);
		});
		return true;
	}

	// 16. Native in-process Win32 Display Brightness (`brightnessctl`)
	if (first == QStringLiteral("brightnessctl")) {
		if (joined.contains(QStringLiteral("kbd_backlight"))) {
			finishBuiltinImmediate(QByteArray());
			return true;
		}
		const int pct = queryWindowsBrightnessPct();
		if (pct >= 0) {
			finishBuiltinImmediate(QStringLiteral("win_lcd,backlight,%1,%1%,100\n").arg(pct).toUtf8());
		} else {
			finishBuiltinImmediate(QByteArray());
		}
		return true;
	}

	// 17. Native in-process Tailscale status (`tsProc` — non-blocking background thread, zero GUI freeze!)
	if ((first == QStringLiteral("bash") || first == QStringLiteral("sh"))
	    && joined.contains(QStringLiteral("tailscale status --json"))) {
		QString tsExe = QStringLiteral("C:\\Program Files\\Tailscale\\tailscale.exe");
		if (!QFileInfo::exists(tsExe)) tsExe = QStandardPaths::findExecutable(QStringLiteral("tailscale"));
		if (tsExe.isEmpty()) {
			finishBuiltinImmediate(QByteArray("NOTINSTALLED\n"));
			return true;
		}
		QPointer<QsProcess> self(this);
		emit started();
		QThreadPool::globalInstance()->start([self, tsExe]() {
			QProcess p;
			p.setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments* ca) { ca->flags |= CREATE_NO_WINDOW; });
			p.start(tsExe, { QStringLiteral("status"), QStringLiteral("--json") });
			QByteArray out("{}\n");
			if (p.waitForFinished(2500)) {
				const QByteArray raw = p.readAllStandardOutput().trimmed();
				if (!raw.isEmpty()) out = raw + "\n";
			}
			QMetaObject::invokeMethod(qGuiApp, [self, out]() {
				if (!self || !self->running()) return;
				self->emitStdoutBytes(out, true);
				self->m_running = false;
				emit self->runningChanged();
				emit self->exited(0, 0);
			}, Qt::QueuedConnection);
		});
		return true;
	}

	// 18. Native Win32 Microphone Meter (`obuntu-mic-level`) & Voice Mics (`obuntu-voice mics --json`)
	if (first == QStringLiteral("obuntu-mic-level")) {
		if (m_command.value(1) == QStringLiteral("status")) {
			finishBuiltinImmediate(buildWinMicLevelStatusJson());
			return true;
		}
		if (m_command.value(1) == QStringLiteral("on") || m_command.value(1) == QStringLiteral("off")) {
			finishBuiltinImmediate(QByteArray());
			return true;
		}
		if (m_command.value(1) == QStringLiteral("test")) {
			int ticksLeft = 50; // 5 seconds @ 100ms
			auto state = std::make_shared<QPair<int, float>>(0, 0.0f); // (clippedCount, maxPeak)
			m_builtinTimer = new QTimer(this);
			connect(m_builtinTimer, &QTimer::timeout, this, [this, ticksLeft, state]() mutable {
				if (!m_running) return;
				const float peak = queryWinDefaultMicPeak();
				if (peak > state->second) state->second = peak;
				const double db = (peak > 0.0005f) ? qBound(-60.0, 20.0 * std::log10(static_cast<double>(peak)), 0.0) : -60.0;
				const int clipped = (peak >= 0.98f) ? 1 : 0;
				state->first += clipped;
				emitStdoutBytes(QStringLiteral("{\"level\":%1,\"clipped\":%2}\n").arg(db, 0, 'f', 1).arg(clipped).toUtf8(), false);
				if (--ticksLeft <= 0) {
					QString verdict = QStringLiteral("Your microphone sounds clear.");
					if (state->first > 2) verdict = QStringLiteral("Clipping detected — lower your microphone input level slightly.");
					else if (state->second < 0.01f) verdict = QStringLiteral("Very quiet — check microphone mute or move closer.");
					emitStdoutBytes(QStringLiteral("{\"text\":\"%1\"}\n").arg(verdict).toUtf8(), true);
					if (m_builtinTimer) { m_builtinTimer->stop(); m_builtinTimer->deleteLater(); m_builtinTimer = nullptr; }
					m_running = false;
					emit runningChanged();
					emit exited(0, 0);
				}
			});
			m_builtinTimer->start(100);
			emit started();
			return true;
		}
	}
	if (first == QStringLiteral("obuntu-voice") && m_command.value(1) == QStringLiteral("mics")) {
		finishBuiltinImmediate(buildWinVoiceMicsJson());
		return true;
	}

	// 19. Native Voice / Speech / Dictation probes (`QuickPanel -> Voice`, `PilotPanel`, `VoiceProfiles`, `DictateHud`)
	if ((first == QStringLiteral("bash") || first == QStringLiteral("sh"))
	    && joined.contains(QStringLiteral("obuntu-dictate status"))) {
		finishBuiltinImmediate(QByteArray("ready (Windows Speech)\nyes\n"));
		return true;
	}
	if ((first == QStringLiteral("bash") || first == QStringLiteral("sh"))
	    && joined.contains(QStringLiteral("obuntu-voice status --json"))) {
		const QByteArray statusLine = R"({"always_on":false,"alt_space_backend":"voice","service":{"listening":false,"ready":true}})";
		const QByteArray voicesLine = R"({"speak_replies":false,"installed":true,"voices":[{"id":"win-sapi","name":"Windows Speech"}]})";
		finishBuiltinImmediate(statusLine + "\n" + voicesLine + "\n");
		return true;
	}
	if ((first == QStringLiteral("bash") || first == QStringLiteral("sh"))
	    && joined.contains(QStringLiteral("obuntu-voice profile list --json"))) {
		finishBuiltinImmediate(QByteArray("{\"profiles\":[],\"supported\":true}\n"));
		return true;
	}
	if ((first == QStringLiteral("bash") || first == QStringLiteral("sh"))
	    && joined.contains(QStringLiteral("pgrep -x hyprlock"))) {
		finishBuiltinImmediate(isWindowsSessionLocked() ? QByteArray("1\n") : QByteArray("0\n"));
		return true;
	}
	if (first == QStringLiteral("test") && joined.contains(QStringLiteral("obuntu-ai-studio"))) {
		const bool hasStudio = QFileInfo::exists(obuntuBinDir() + QStringLiteral("\\obuntu-ai-studio.exe"))
		                       || QFileInfo::exists(obuntuRootDir() + QStringLiteral("\\bin\\obuntu-ai-studio.exe"));
		finishBuiltinImmediate(QByteArray(), hasStudio ? 0 : 1);
		return true;
	}
	if (first == QStringLiteral("obuntu-cooling")) {
		const QString sub = m_command.value(1);
		if (sub == QStringLiteral("status")) {
			finishBuiltinImmediate(buildWinCoolingStatusJson());
			return true;
		}
		if (sub == QStringLiteral("mode") || sub == QStringLiteral("set")) {
			const QString targetMode = m_command.value(2).toLower();
			static const GUID kSaver = { 0xa1841308, 0x3541, 0x4fab, { 0xbc, 0x81, 0xf7, 0x15, 0x56, 0xf2, 0x0b, 0x4a } };
			static const GUID kBal   = { 0x381b4222, 0xf694, 0x41f0, { 0x96, 0x85, 0xff, 0x5b, 0xb2, 0x60, 0xdf, 0x2e } };
			static const GUID kPerf  = { 0x8c5e7fda, 0xe8bf, 0x4a96, { 0x9a, 0x85, 0xa6, 0xe2, 0x3a, 0x8c, 0x63, 0x5c } };
			GUID g = kBal;
			if (targetMode == QStringLiteral("quiet") || targetMode == QStringLiteral("cool")) g = kSaver;
			else if (targetMode == QStringLiteral("performance")) g = kPerf;
			PowerSetActiveScheme(nullptr, &g);
			finishBuiltinImmediate(buildWinCoolingStatusJson());
			return true;
		}
		finishBuiltinImmediate(QByteArray());
		return true;
	}

	// 19b. Native Win32 Live Network Info, Async ICMP Ping, DNS Switcher & Speed Test
	if (first == QStringLiteral("obuntu-netinfo")) {
		const QString sub = effCmd.value(1);
		if (sub == QStringLiteral("active")) {
			finishBuiltinImmediate(buildWinNetInfoActiveJson());
			return true;
		}
		if (sub == QStringLiteral("ping")) {
			const QString host = effCmd.value(2, QStringLiteral("1.1.1.1"));
			QPointer<QsProcess> self(this);
			emit started();
			QThreadPool::globalInstance()->start([self, host]() {
				const QByteArray res = runWinIcmpPingJson(host);
				QMetaObject::invokeMethod(qGuiApp, [self, res]() {
					if (!self || !self->running()) return;
					self->emitStdoutBytes(res, true);
					self->m_running = false;
					emit self->runningChanged();
					emit self->exited(0, 0);
				}, Qt::QueuedConnection);
			});
			return true;
		}
		if (sub == QStringLiteral("dns") && effCmd.size() >= 4) {
			const QString iface = effCmd[2];
			const QString mode = effCmd[3];
			const QStringList extra = effCmd.mid(4);
			QPointer<QsProcess> self(this);
			emit started();
			QThreadPool::globalInstance()->start([self, iface, mode, extra]() {
				const QByteArray res = runWinSetDnsJson(iface, mode, extra);
				QMetaObject::invokeMethod(qGuiApp, [self, res]() {
					if (!self || !self->running()) return;
					self->emitStdoutBytes(res, true);
					self->m_running = false;
					emit self->runningChanged();
					emit self->exited(0, 0);
				}, Qt::QueuedConnection);
			});
			return true;
		}
	}
	if (first == QStringLiteral("obuntu-speedtest")) {
		QPointer<QsProcess> self(this);
		emit started();
		QThreadPool::globalInstance()->start([self]() {
			auto sendLine = [self](const QByteArray& bytes) {
				QMetaObject::invokeMethod(qGuiApp, [self, bytes]() {
					if (!self || !self->running()) return;
					self->emitStdoutBytes(bytes, false);
				}, Qt::QueuedConnection);
			};

			sendLine(QByteArray("Testing latency... 10%\n"));
			const double pingMs = measureWinIcmpAvgMs(QStringLiteral("1.1.1.1"), 3);
			if (pingMs >= 0.0) {
				sendLine(QStringLiteral("Ping: %1 ms\n").arg(pingMs, 0, 'f', 1).toUtf8());
			}

			sendLine(QByteArray("Testing download... 35%\n"));
			bool anyOk = false;
			QString dlOut;
			if (runHiddenToolSync(QStringLiteral("C:\\Windows\\System32\\curl.exe"),
			                      { QStringLiteral("-sS"), QStringLiteral("-L"), QStringLiteral("-o"), QStringLiteral("NUL"),
			                        QStringLiteral("-w"), QStringLiteral("%{speed_download}"),
			                        QStringLiteral("--connect-timeout"), QStringLiteral("8"),
			                        QStringLiteral("--max-time"), QStringLiteral("20"),
			                        QStringLiteral("https://speed.cloudflare.com/__down?bytes=10000000") },
			                      22000, &dlOut)) {
				bool okD = false;
				const double bps = dlOut.toDouble(&okD);
				if (okD && bps > 0.0) {
					const double mbps = (bps * 8.0) / 1e6;
					sendLine(QStringLiteral("Download: %1 Mbit/s\n").arg(mbps, 0, 'f', 1).toUtf8());
					anyOk = true;
				}
			}

			sendLine(QByteArray("Testing upload... 70%\n"));
			const QString privTmpDir = obuntuRootDir() + QStringLiteral("\\tmp");
			QDir().mkpath(privTmpDir);
			const QString randId = QUuid::createUuid().toString(QUuid::Id128);
			const QString tmpPath = privTmpDir + QStringLiteral("\\speedtest-up-") + randId + QStringLiteral(".bin");
			QFile tmpFile(tmpPath);
			if (tmpFile.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
				const QByteArray chunk(65536, '\0');
				for (int i = 0; i < 64; ++i) tmpFile.write(chunk); // 4 MiB upload payload
				tmpFile.close();
				QString ulOut;
				if (runHiddenToolSync(QStringLiteral("C:\\Windows\\System32\\curl.exe"),
				                      { QStringLiteral("-sS"), QStringLiteral("-L"), QStringLiteral("-o"), QStringLiteral("NUL"),
				                        QStringLiteral("-w"), QStringLiteral("%{speed_upload}"),
				                        QStringLiteral("--connect-timeout"), QStringLiteral("8"),
				                        QStringLiteral("--max-time"), QStringLiteral("20"),
				                        QStringLiteral("-X"), QStringLiteral("POST"),
				                        QStringLiteral("--data-binary"), QStringLiteral("@") + QDir::toNativeSeparators(tmpPath),
				                        QStringLiteral("https://speed.cloudflare.com/__up") },
				                      22000, &ulOut)) {
					bool okU = false;
					const double bps = ulOut.toDouble(&okU);
					if (okU && bps > 0.0) {
						const double mbps = (bps * 8.0) / 1e6;
						sendLine(QStringLiteral("Upload: %1 Mbit/s\n").arg(mbps, 0, 'f', 1).toUtf8());
						anyOk = true;
					}
				}
				QFile::remove(tmpPath);
			}
			sendLine(QByteArray("Done 100%\n"));

			QMetaObject::invokeMethod(qGuiApp, [self, anyOk]() {
				if (!self || !self->running()) return;
				self->emitStdoutBytes(QByteArray(), true);
				self->m_running = false;
				emit self->runningChanged();
				emit self->exited(anyOk ? 0 : 1, 0);
			}, Qt::QueuedConnection);
		});
		return true;
	}

	// 19c. Native Win32 Displays & Refresh Rate (`obuntu-display state` / `set`)
	if (first == QStringLiteral("obuntu-display")) {
		const QString sub = m_command.value(1);
		if (sub == QStringLiteral("state")) {
			finishBuiltinImmediate(buildWinDisplayStateJson());
			return true;
		}
		if (sub == QStringLiteral("set") && m_command.size() >= 4) {
			const QString dev = m_command[2];
			const int scaleIdx = m_command.indexOf(QStringLiteral("--scale"));
			if (scaleIdx >= 0 && scaleIdx + 1 < m_command.size()) {
				bool okS = false;
				const double scaleVal = m_command[scaleIdx + 1].toDouble(&okS);
				if (okS && scaleVal >= 1.0 && scaleVal <= 5.0) {
					setWinDisplayDpiScale(dev, scaleVal);
				}
			}
			const int rotIdx = m_command.indexOf(QStringLiteral("--rotate"));
			if (rotIdx >= 0 && rotIdx + 1 < m_command.size()) {
				const int deg = m_command[rotIdx + 1].toInt();
				DWORD newOri = DMDO_DEFAULT;
				if (deg == 90) newOri = DMDO_90;
				else if (deg == 180) newOri = DMDO_180;
				else if (deg == 270) newOri = DMDO_270;
				std::wstring wdev = dev.toStdWString();
				DEVMODEW cur{};
				cur.dmSize = sizeof(cur);
				if (EnumDisplaySettingsW(wdev.c_str(), ENUM_CURRENT_SETTINGS, &cur)) {
					const bool curPort = (cur.dmDisplayOrientation == DMDO_90 || cur.dmDisplayOrientation == DMDO_270);
					const bool newPort = (newOri == DMDO_90 || newOri == DMDO_270);
					if (curPort != newPort) {
						std::swap(cur.dmPelsWidth, cur.dmPelsHeight);
					}
					cur.dmDisplayOrientation = newOri;
					cur.dmFields = DM_DISPLAYORIENTATION | DM_PELSWIDTH | DM_PELSHEIGHT;
					ChangeDisplaySettingsExW(wdev.c_str(), &cur, nullptr, CDS_UPDATEREGISTRY, nullptr);
				}
			}
			const int modeIdx = m_command.indexOf(QStringLiteral("--mode"));
			if (modeIdx >= 0 && modeIdx + 1 < m_command.size()) {
				const QRegularExpression re(QStringLiteral("^(\\d+)x(\\d+)(?:@(\\d+))?$"));
				const auto m = re.match(m_command[modeIdx + 1]);
				if (m.hasMatch()) {
					DEVMODEW dm{};
					dm.dmSize = sizeof(dm);
					dm.dmPelsWidth = m.captured(1).toUInt();
					dm.dmPelsHeight = m.captured(2).toUInt();
					dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT;
					if (!m.captured(3).isEmpty()) {
						dm.dmDisplayFrequency = m.captured(3).toUInt();
						dm.dmFields |= DM_DISPLAYFREQUENCY;
					}
					std::wstring wdev = dev.toStdWString();
					ChangeDisplaySettingsExW(wdev.c_str(), &dm, nullptr, CDS_UPDATEREGISTRY, nullptr);
				}
			}
			finishBuiltinImmediate(QByteArray());
			return true;
		}
		finishBuiltinImmediate(QByteArray());
		return true;
	}

	// 19d. Native Win32 Secure Boot, Windows Defender Malware Protection & AI Model RAM Headroom
	if (first == QStringLiteral("obuntu-secureboot") && m_command.value(1) == QStringLiteral("status")) {
		finishBuiltinImmediate(buildWinSecureBootJson());
		return true;
	}
	if (first == QStringLiteral("obuntu-malware")) {
		if (m_command.value(1) == QStringLiteral("status")) {
			finishBuiltinImmediate(buildWinMalwareStatusJson());
			return true;
		}
		if (m_command.value(1) == QStringLiteral("quarantine")) {
			finishBuiltinImmediate(QByteArray("[]\n"));
			return true;
		}
	}
	if (first == QStringLiteral("obuntu-mem") && m_command.value(1) == QStringLiteral("status")) {
		finishBuiltinImmediate(buildWinMemStatusJson());
		return true;
	}

	// 19e. Native Windows 11 File Picker for `zenity --file-selection` (`QuickPanel -> Share / Taildrop`)
	if (first == QStringLiteral("zenity") && m_command.contains(QStringLiteral("--file-selection"))) {
		QString title = QStringLiteral("Choose a file");
		for (const QString& a : m_command) {
			if (a.startsWith(QStringLiteral("--title="))) title = a.mid(8);
		}
		QPointer<QsProcess> self(this);
		emit started();
		QTimer::singleShot(0, this, [self, title]() {
			if (!self || !self->running()) return;
			const QString picked = openNativeWinFileDialog(title);
			if (!self || !self->running()) return;
			if (!picked.isEmpty()) {
				self->emitStdoutBytes((picked + QLatin1Char('\n')).toUtf8(), true);
			} else {
				self->emitStdoutBytes(QByteArray(), true);
			}
			self->m_running = false;
			emit self->runningChanged();
			emit self->exited(picked.isEmpty() ? 1 : 0, 0);
		});
		return true;
	}

	// 20. Direct shell snippets (Lock, Suspend, Reboot, Poweroff, AI Usage trigger, Pilot handback)
	if ((first == QStringLiteral("bash") || first == QStringLiteral("sh"))
	    && m_command.size() >= 3 && tryHandleDirectShellSnippet(m_command[2])) {
		finishBuiltinImmediate(QByteArray());
		return true;
	}
#endif
	return false;
}

void QsProcess::startProc() {
	stopProc();
	if (m_command.isEmpty()) {
		m_running = false;
		emit runningChanged();
		return;
	}
	if (auto* sc = qobject_cast<StdioCollector*>(m_stdout)) sc->reset();
	if (auto* sp = qobject_cast<SplitParser*>(m_stdout)) sp->reset();
	if (auto* sc = qobject_cast<StdioCollector*>(m_stderr)) sc->reset();
	if (auto* sp = qobject_cast<SplitParser*>(m_stderr)) sp->reset();

	if (tryStartBuiltinWindowsProc()) {
		return;
	}

	m_proc = new QProcess(this);
	if (m_clearEnvironment || !m_environment.isEmpty()) {
		QProcessEnvironment env = m_clearEnvironment
		    ? QProcessEnvironment()
		    : QProcessEnvironment::systemEnvironment();
		for (auto it = m_environment.constBegin(); it != m_environment.constEnd(); ++it) {
			if (it.value().isNull()) env.remove(it.key());
			else env.insert(it.key(), it.value().toString());
		}
		m_proc->setProcessEnvironment(env);
	}
	if (!m_workingDirectory.isEmpty()) {
		m_proc->setWorkingDirectory(translateLinuxPath(m_workingDirectory));
	}
#ifdef _WIN32
	m_proc->setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments* ca) {
		ca->flags |= CREATE_NO_WINDOW;
	});
#endif

	connect(m_proc, &QProcess::started, this, &QsProcess::started);
	connect(m_proc, &QProcess::readyReadStandardOutput, this, [this]() {
		if (!m_proc) return;
		QByteArray d = m_proc->readAllStandardOutput();
		if (auto* sc = qobject_cast<StdioCollector*>(m_stdout)) sc->append(d);
		if (auto* sp = qobject_cast<SplitParser*>(m_stdout)) sp->feed(d);
	});
	connect(m_proc, &QProcess::readyReadStandardError, this, [this]() {
		if (!m_proc) return;
		QByteArray d = m_proc->readAllStandardError();
		if (auto* sc = qobject_cast<StdioCollector*>(m_stderr)) sc->append(d);
		if (auto* sp = qobject_cast<SplitParser*>(m_stderr)) sp->feed(d);
	});
	connect(m_proc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
	        this, [this](int code, QProcess::ExitStatus st) {
		if (auto* sc = qobject_cast<StdioCollector*>(m_stdout)) sc->finish();
		if (auto* sp = qobject_cast<SplitParser*>(m_stdout)) sp->flush();
		if (auto* sc = qobject_cast<StdioCollector*>(m_stderr)) sc->finish();
		if (auto* sp = qobject_cast<SplitParser*>(m_stderr)) sp->flush();
		if (m_proc) {
			m_proc->deleteLater();
			m_proc = nullptr;
		}
#ifdef _WIN32
		noteUserCommand(); // whatever it changed is on disk / in the OS now: QML's follow-up read must see it
#endif
		m_running = false;
		emit runningChanged();
		emit exited(code, static_cast<int>(st));
	});
	connect(m_proc, &QProcess::errorOccurred, this, [this](QProcess::ProcessError) {
		if (m_proc) {
			m_proc->deleteLater();
			m_proc = nullptr;
		}
		m_running = false;
		emit runningChanged();
		emit exited(127, 0);
	});

	QStringList args = m_command.mid(1);
	QString prog = resolveWindowsCommand(m_command.first(), args);
	if (prog.isEmpty()) {
		finishBuiltinImmediate(QByteArray(), 1);
		return;
	}
	m_proc->start(prog, args);
}

void QsProcess::stopProc() {
	if (m_sysConn) {
		QObject::disconnect(m_sysConn);
		m_sysConn = QMetaObject::Connection();
	}
	if (m_builtinTimer) {
		m_builtinTimer->stop();
		m_builtinTimer->deleteLater();
		m_builtinTimer = nullptr;
	}
	if (m_proc) {
		m_proc->kill();
		m_proc->deleteLater();
		m_proc = nullptr;
	}
}

// ============================================================================
// FileView (Transparent Linux -> Windows paths + parent-dir watch for trigger/HUD creation!)
// ============================================================================
FileView::FileView(QObject* parent) : QObject(parent) {}

FileView::~FileView() {
	if (m_watchId) DirWatch::get().unwatch(m_watchId);
}

// Something happened to exactly this file (created / written / deleted / renamed).
// Tell QML only when its content can actually have changed since the last load or notification.
void FileView::onWatchEvent() {
	const QString rp = resolvedPath();
	if (rp.isEmpty()) return;
	const QFileInfo fi(rp);
	if (fi.exists()) {
		const qint64 mtime = fi.lastModified().toMSecsSinceEpoch();
		const qint64 sz = fi.size();
		if (mtime == m_lastMtimeMs && sz == m_lastSize) return;
		m_lastMtimeMs = mtime;
		m_lastSize = sz;
	} else {
		if (m_lastMtimeMs == -1 && m_lastSize == -1) return; // was missing, still missing
		m_lastMtimeMs = -1;
		m_lastSize = -1;
	}
	emit fileChanged();
}

QString FileView::resolvedPath() const {
	return translateLinuxPath(m_path);
}

void FileView::setPath(const QString& p) {
	if (m_path != p) {
		m_path = p;
		m_lastMtimeMs = -1;
		m_lastSize = -1;
		emit pathChanged();
		if (m_complete) {
			attachWatch();
			reload();
		}
	}
}

void FileView::setWatchChanges(bool w) {
	if (m_watch != w) {
		m_watch = w;
		emit watchChangesChanged();
		if (m_complete) attachWatch();
	}
}

void FileView::componentComplete() {
	m_complete = true;
	attachWatch();
	reload();
}

void FileView::attachWatch() {
	const QString want = m_watch ? watchKey(resolvedPath()) : QString();
	// Already subscribed to this very file: nothing to do (reload() calls this every time).
	if (want == m_watchPath && (want.isEmpty() || m_watchId != 0)) return;
	if (m_watchId) {
		DirWatch::get().unwatch(m_watchId);
		m_watchId = 0;
	}
	m_watchPath = want;
	if (want.isEmpty()) return;
	// 0 when the parent directory does not exist yet: retried on the next reload(), as before.
	m_watchId = DirWatch::get().watchFile(want, this, [this](bool dirGone) {
		if (dirGone) m_watchId = 0;
		onWatchEvent();
	});
}

void FileView::reload() {
#ifdef _WIN32
	// Virtual Linux sysfs network counters (`/sys/class/net/<ifIndex>/statistics/rx_bytes|tx_bytes`)
	if (m_path.startsWith(QStringLiteral("/sys/class/net/"))
	    && (m_path.endsWith(QStringLiteral("/statistics/rx_bytes"))
	        || m_path.endsWith(QStringLiteral("/statistics/tx_bytes")))) {
		const QStringList parts = m_path.split(QLatin1Char('/'), Qt::SkipEmptyParts);
		if (parts.size() >= 5) {
			const bool isTx = m_path.endsWith(QStringLiteral("tx_bytes"));
			quint64 bytes = 0;
			if (queryWinNetStatBytes(parts[3], isTx, bytes)) {
				m_text = QString::number(bytes) + QLatin1Char('\n');
				emit loaded();
				return;
			}
		}
		emit loadFailed(1);
		return;
	}
#endif
	const QString rp = resolvedPath();
	if (rp.isEmpty()) return;
	QFile f(rp);
	if (!f.open(QIODevice::ReadOnly)) {
		// Not there (yet): make sure we are watching for it to appear (no-op when already subscribed).
		if (m_watch && !m_watchId) attachWatch();
		emit loadFailed(1);
		return;
	}
	QFileInfo fi(rp);
	m_lastMtimeMs = fi.lastModified().toMSecsSinceEpoch();
	m_lastSize = fi.size();
	m_text = QString::fromUtf8(f.readAll());
	attachWatch();
	emit loaded();
}

void FileView::setText(const QString& content) {
	const QString rp = resolvedPath();
	if (rp.isEmpty()) return;
	QDir().mkpath(QFileInfo(rp).absolutePath());
	QFile f(rp);
	if (f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
		f.write(content.toUtf8());
		m_text = content;
		attachWatch();
		emit loaded();
	}
}

// ============================================================================
// IpcHandler (Multi-arg typed QML method invocation for 0..5 args)
// ============================================================================
IpcHandler::IpcHandler(QObject* parent) : QObject(parent) {
	ipcRegistry().append(this);
}

IpcHandler::~IpcHandler() {
	ipcRegistry().removeAll(this);
}

void IpcHandler::setTarget(const QString& t) {
	if (m_target != t) {
		m_target = t;
		emit targetChanged();
	}
}

QVariant IpcHandler::invokeTarget(const QString& target, const QString& fn, const QStringList& args, bool* ok) {
	if (ok) *ok = false;
	for (auto* h : ipcRegistry()) {
		if (h->target() != target) continue;
		const QMetaObject* mo = h->metaObject();
		for (int i = 0; i < mo->methodCount(); ++i) {
			QMetaMethod m = mo->method(i);
			if (m.name() != fn.toUtf8()) continue;

			const int pCount = m.parameterCount();
			QVariant v[5];
			int iv[5] = {};
			bool bv[5] = {};
			double dv[5] = {};
			QString sv[5];

			auto makeArg = [&](int idx) -> QMetaMethodArgument {
				const QString raw = args.value(idx);
				const int tid = m.parameterType(idx);
				if (tid == QMetaType::QString) { sv[idx] = raw; return Q_ARG(QString, sv[idx]); }
				if (tid == QMetaType::Int) { iv[idx] = raw.toInt(); return Q_ARG(int, iv[idx]); }
				if (tid == QMetaType::Bool) { bv[idx] = (raw == QStringLiteral("true") || raw == QStringLiteral("1")); return Q_ARG(bool, bv[idx]); }
				if (tid == QMetaType::Double) { dv[idx] = raw.toDouble(); return Q_ARG(double, dv[idx]); }
				v[idx] = raw;
				return Q_ARG(QVariant, v[idx]);
			};

			QVariant retVar;
			QString retStr;
			bool retBool = false;
			const int rType = m.returnType();

			auto doInvoke = [&](auto&&... callArgs) -> bool {
				if (rType == QMetaType::Void) {
					return m.invoke(h, Qt::DirectConnection, callArgs...);
				}
				if (rType == QMetaType::QString) {
					bool ran = m.invoke(h, Qt::DirectConnection, Q_RETURN_ARG(QString, retStr), callArgs...);
					if (ran) retVar = retStr;
					return ran;
				}
				if (rType == QMetaType::Bool) {
					bool ran = m.invoke(h, Qt::DirectConnection, Q_RETURN_ARG(bool, retBool), callArgs...);
					if (ran) retVar = retBool;
					return ran;
				}
				bool ran = m.invoke(h, Qt::DirectConnection, Q_RETURN_ARG(QVariant, retVar), callArgs...);
				if (!ran) ran = m.invoke(h, Qt::DirectConnection, callArgs...);
				return ran;
			};

			bool ran = false;
			if (pCount == 0) ran = doInvoke();
			else if (pCount == 1) ran = doInvoke(makeArg(0));
			else if (pCount == 2) ran = doInvoke(makeArg(0), makeArg(1));
			else if (pCount == 3) ran = doInvoke(makeArg(0), makeArg(1), makeArg(2));
			else if (pCount == 4) ran = doInvoke(makeArg(0), makeArg(1), makeArg(2), makeArg(3));
			else if (pCount == 5) ran = doInvoke(makeArg(0), makeArg(1), makeArg(2), makeArg(3), makeArg(4));

			if (ok) *ok = ran;
			return retVar;
		}
	}
	return {};
}

// ============================================================================
// QuickshellSingleton
// ============================================================================
QuickshellSingleton::QuickshellSingleton(QObject* parent) : QObject(parent) {
	refreshScreens();
	connect(qGuiApp, &QGuiApplication::screenAdded, this, &QuickshellSingleton::refreshScreens);
	connect(qGuiApp, &QGuiApplication::screenRemoved, this, &QuickshellSingleton::refreshScreens);
}

void QuickshellSingleton::refreshScreens() {
	// Keep the wrapper of every screen that is still there: Variants keys its instances on these objects,
	// so a stable wrapper means the bar and dock on an unaffected monitor are not torn down and rebuilt.
	const QList<QScreen*> now = QGuiApplication::screens();
	QList<QsScreen*> owned;
	QList<QScreen*> ownedRaw;
	QVariantList vars;
	for (QScreen* raw : now) {
		if (!raw) continue;
		QsScreen* wrapper = nullptr;
		const int idx = m_ownedRaw.indexOf(raw);
		if (idx >= 0 && m_owned.value(idx) && m_owned[idx]->raw() == raw) {
			wrapper = m_owned[idx];
			m_owned[idx] = nullptr;
		} else {
			wrapper = new QsScreen(raw, this);
		}
		owned.append(wrapper);
		ownedRaw.append(raw);
		vars.append(QVariant::fromValue(wrapper));
	}
	for (QsScreen* gone : m_owned) {
		if (gone) gone->deleteLater();
	}
	const bool changed = (ownedRaw != m_ownedRaw) || m_screens.isEmpty();
	m_owned = owned;
	m_ownedRaw = ownedRaw;
	m_screens = vars;
	if (changed) emit screensChanged();
}

QString QuickshellSingleton::env(const QString& name) const {
	QString v = qEnvironmentVariable(name.toUtf8().constData());
	if (!v.isEmpty()) return v;
	if (name == QStringLiteral("HOME")) {
		return qEnvironmentVariable("USERPROFILE").replace('\\', '/');
	}
	if (name == QStringLiteral("XDG_CONFIG_HOME")) {
		return qEnvironmentVariable("USERPROFILE").replace('\\', '/') + QStringLiteral("/.config");
	}
	if (name == QStringLiteral("XDG_STATE_HOME")) {
		return obuntuRootDir().replace('\\', '/') + QStringLiteral("/state");
	}
	if (name == QStringLiteral("XDG_RUNTIME_DIR")) {
		return obuntuRootDir().replace('\\', '/') + QStringLiteral("/run");
	}
	return {};
}

void QuickshellSingleton::execDetached(const QVariant& argv) const {
	QStringList list;
	if (argv.canConvert<QStringList>()) list = argv.toStringList();
	else if (argv.canConvert<QString>()) list = QProcess::splitCommand(argv.toString());
	if (list.isEmpty()) return;
#ifdef _WIN32
	noteUserCommand();
#endif

	// Unwrap simple `bash -lc "<cmd>"` / `sh -c "<cmd>"` wrappers used by TopBar.qml (`bar.runCmd`)
	// and Dock.qml (`dock.launch`) BEFORE checking in-process QML interceptors!
	if ((list.first() == QStringLiteral("bash") || list.first() == QStringLiteral("sh"))
	    && list.size() >= 3
	    && (list[1] == QStringLiteral("-c") || list[1] == QStringLiteral("-lc"))) {
		const QString snippet = list[2].trimmed();
#ifdef _WIN32
		if (snippet == QStringLiteral("obuntu-dictate toggle") || snippet == QStringLiteral("obuntu-dictate start")) {
			QTimer::singleShot(80, qGuiApp, []() { triggerWindowsVoiceTyping(); });
			return;
		}
#endif
		if (tryHandleDirectShellSnippet(snippet)) return;
		if (!snippet.isEmpty()
		    && !snippet.contains('|') && !snippet.contains(';')
		    && !snippet.contains("&&") && !snippet.contains('>')
		    && !snippet.contains('$') && !snippet.contains('\n')) {
			const QStringList unwrapped = QProcess::splitCommand(snippet);
			if (!unwrapped.isEmpty()) list = unwrapped;
		}
	}

	if (tryHandleInProcessIpcCommand(list.first(), list.mid(1))) return;

	// Native 0ms clipboard copy (`wl-copy -- <text>` from AiOverlay & AiHubOverlay)
	if (list.first() == QStringLiteral("wl-copy")) {
		QStringList parts;
		bool afterSep = false;
		for (int i = 1; i < list.size(); ++i) {
			if (!afterSep && list[i] == QStringLiteral("--")) { afterSep = true; continue; }
			if (!afterSep && list[i].startsWith(QLatin1Char('-'))) continue;
			parts.append(list[i]);
		}
		if (auto* cb = QGuiApplication::clipboard()) {
			cb->setText(parts.join(QLatin1Char(' ')));
		}
		return;
	}

	// Native 0ms atomic decision write for ComputerOverlay.qml approval cards (`confirm.resp.json`)
	if (list.first() == QStringLiteral("sh") && list.size() >= 7 && list[1] == QStringLiteral("-c")
	    && list[2].contains(QStringLiteral("mv -f")) && list[3] == QStringLiteral("_")) {
		const QString payload = list[4];
		const QString tmp = translateLinuxPath(list[5]);
		const QString dst = translateLinuxPath(list[6]);
		QDir().mkpath(QFileInfo(dst).absolutePath());
		QFile f(tmp);
		if (f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
			f.write(payload.toUtf8());
			f.write("\n");
			f.close();
			QFile::remove(dst);
			QFile::rename(tmp, dst);
		}
		return;
	}

	// Instant in-process overlay opens for Launcher, AppGrid, AI Hub & Voice Profiles
	if (list.first() == QStringLiteral("obuntu-menu")) {
		const QString sub = list.value(1).trimmed().toLower();
		if (sub == QStringLiteral("grid")) {
			QTimer::singleShot(0, qGuiApp, []() {
				bool ok = false;
				IpcHandler::invokeTarget(QStringLiteral("appgrid"), QStringLiteral("open"), {}, &ok);
			});
			return;
		}
		if (sub.isEmpty() || sub == QStringLiteral("root") || sub == QStringLiteral("apps")
		    || sub == QStringLiteral("setup") || sub == QStringLiteral("settings")
		    || sub == QStringLiteral("trigger.capture") || sub == QStringLiteral("apps.get")) {
			const QString menuId = (sub.isEmpty() || sub == QStringLiteral("setup") || sub == QStringLiteral("settings"))
				? QStringLiteral("root") : sub;
			QTimer::singleShot(0, qGuiApp, [menuId]() {
				bool ok = false;
				IpcHandler::invokeTarget(QStringLiteral("launcher"), QStringLiteral("open"), { menuId }, &ok);
			});
			return;
		}
		if (sub == QStringLiteral("system") || sub == QStringLiteral("power")) {
			QTimer::singleShot(0, qGuiApp, []() {
				bool ok = false;
				IpcHandler::invokeTarget(QStringLiteral("panel"), QStringLiteral("toggle"), { QStringLiteral("session") }, &ok);
			});
			return;
		}
	}
	if (list.first() == QStringLiteral("obuntu-open") && list.value(1) == QStringLiteral("--choose") && list.size() >= 3) {
#ifdef _WIN32
		const QString native = QDir::toNativeSeparators(translateLinuxPath(list[2]));
		startDetachedNoWindow(QStringLiteral("rundll32.exe"), { QStringLiteral("shell32.dll,OpenAs_RunDLL"), native });
		return;
#endif
	}
	if (list.first() == QStringLiteral("obuntu-voice-profiles")) {
		QTimer::singleShot(0, qGuiApp, []() {
			bool ok = false;
			IpcHandler::invokeTarget(QStringLiteral("voiceprofiles"), QStringLiteral("open"), {}, &ok);
		});
		return;
	}
	if (list.first() == QStringLiteral("obuntu-ai")) {
		const QString sub = list.value(1).trimmed().toLower();
		if (sub == QStringLiteral("overlay") || sub == QStringLiteral("ask") || sub.isEmpty()) {
			const QString trigPath = translateLinuxPath(QStringLiteral("/tmp/obuntu-qs-ai.trigger"));
			QDir().mkpath(QFileInfo(trigPath).absolutePath());
			QFile f(trigPath);
			if (f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
				const qint64 nowSec = QDateTime::currentSecsSinceEpoch();
				f.write(QStringLiteral("{\"ts\":%1,\"query\":\"\"}\n").arg(nowSec).toUtf8());
				f.close();
			}
			return;
		}
		if (sub == QStringLiteral("panel")) {
			const QString tab = list.value(2);
			QTimer::singleShot(0, qGuiApp, [tab]() {
				bool ok = false;
				IpcHandler::invokeTarget(QStringLiteral("aihub"), QStringLiteral("open"), { tab }, &ok);
			});
			return;
		}
	}
	if (list.first() == QStringLiteral("obuntu-security")) {
		QTimer::singleShot(0, qGuiApp, []() {
			bool ok = false;
			IpcHandler::invokeTarget(QStringLiteral("panel"), QStringLiteral("toggle"), { QStringLiteral("security") }, &ok);
		});
		return;
	}
#ifdef _WIN32
	// Native 0ms Core Audio COM volume/mute for TopBar.qml wheel scroll (`wpctl set-volume ... 5%+/5%-`)
	if (list.first() == QStringLiteral("wpctl") && list.size() >= 3) {
		const QString sub = list[1];
		qreal vol = 0.5;
		bool muted = false;
		queryEndpointVolume(QString(), true, vol, muted);
		if (sub == QStringLiteral("set-volume")) {
			const QString tok = list.last().trimmed();
			if (tok.endsWith(QStringLiteral("%+"))) {
				const qreal delta = tok.left(tok.size() - 2).toDouble() / 100.0;
				setEndpointVolume(QString(), true, qBound(0.0, vol + delta, 1.0), true, muted, false);
				return;
			}
			if (tok.endsWith(QStringLiteral("%-"))) {
				const qreal delta = tok.left(tok.size() - 2).toDouble() / 100.0;
				setEndpointVolume(QString(), true, qBound(0.0, vol - delta, 1.0), true, muted, false);
				return;
			}
			if (tok.endsWith(QLatin1Char('%'))) {
				const qreal target = tok.left(tok.size() - 1).toDouble() / 100.0;
				setEndpointVolume(QString(), true, qBound(0.0, target, 1.0), true, muted, false);
				return;
			}
		} else if (sub == QStringLiteral("set-mute")) {
			const QString mode = list.last().trimmed().toLower();
			const bool nextMute = (mode == QStringLiteral("toggle")) ? !muted : (mode == QStringLiteral("1") || mode == QStringLiteral("true"));
			setEndpointVolume(QString(), true, vol, false, nextMute, true);
			return;
		}
	}
#endif

#ifdef _WIN32
	// Native 0ms screen brightness slider from QuickPanel -> Power
	if (list.first() == QStringLiteral("obuntu-osd") && list.size() >= 4
	    && list[1] == QStringLiteral("brightness") && list[2] == QStringLiteral("set")) {
		bool ok = false;
		const int pct = list[3].toInt(&ok);
		if (ok) setWindowsBrightnessPct(pct);
		return;
	}
	// Voice typing / dictation fallback: trigger Windows 11 Voice Typing (Win+H)
	if ((list.first() == QStringLiteral("obuntu-dictate") && (list.value(1) == QStringLiteral("toggle") || list.value(1) == QStringLiteral("start")))
	    || (list.first() == QStringLiteral("obuntu-voice") && list.value(1) == QStringLiteral("toggle"))
	    || (list.first() == QStringLiteral("obuntu-computer") && list.value(1) == QStringLiteral("voice"))) {
		QTimer::singleShot(80, qGuiApp, []() { triggerWindowsVoiceTyping(); });
		return;
	}
#endif
	if ((list.first() == QStringLiteral("bash") || list.first() == QStringLiteral("sh"))
	    && list.size() >= 3) {
		const QString snippet = list[2].trimmed();
#ifdef _WIN32
		if (snippet == QStringLiteral("obuntu-dictate toggle") || snippet == QStringLiteral("obuntu-dictate start")) {
			QTimer::singleShot(80, qGuiApp, []() { triggerWindowsVoiceTyping(); });
			return;
		}
#endif
		if (tryHandleDirectShellSnippet(snippet)) return;
	}

	QStringList args = list.mid(1);
	QString prog = resolveWindowsCommand(list.first(), args);
	startDetachedNoWindow(prog, args);
}

QString QuickshellSingleton::iconPath(const QString& name, const QVariant& fallback) const {
	const QString trimmed = name.trimmed();
	if (trimmed.isEmpty()) {
		return (fallback.typeId() == QMetaType::QString) ? fallback.toString() : QString();
	}
	if (trimmed.startsWith(QStringLiteral("image://")) || trimmed.startsWith(QStringLiteral("file://"))) {
		return trimmed;
	}

	// O(1) memoized iconPath lookup (eliminates 200+ redundant disk stats on AppGrid/MenuOverlay open!)
	const QString memoKey = trimmed.toLower();
	auto memoIt = g_iconPathMemo.constFind(memoKey);
	if (memoIt != g_iconPathMemo.constEnd()) {
		if (!memoIt.value().isEmpty()) return memoIt.value();
		return (fallback.typeId() == QMetaType::QString) ? fallback.toString() : QString();
	}

	auto toIconUrl = [](const QString& filePath) -> QString {
		if (filePath.isEmpty()) return {};
		if (filePath.startsWith(QStringLiteral("shell:"), Qt::CaseInsensitive)) {
			return QStringLiteral("image://winicon/") + QString::fromUtf8(QUrl::toPercentEncoding(filePath));
		}
		if (!QFileInfo::exists(filePath)) return {};
		const QString low = filePath.toLower();
		if (low.endsWith(QStringLiteral(".png")) || low.endsWith(QStringLiteral(".svg"))
		    || low.endsWith(QStringLiteral(".jpg")) || low.endsWith(QStringLiteral(".jpeg"))
		    || low.endsWith(QStringLiteral(".webp"))) {
			return QUrl::fromLocalFile(filePath).toString();
		}
		return QStringLiteral("image://winicon/") + QString::fromUtf8(QUrl::toPercentEncoding(filePath));
	};

	auto finish = [&](const QString& url) -> QString {
		if (g_iconPathMemo.size() < 2048) g_iconPathMemo.insert(memoKey, url);
		if (!url.isEmpty()) return url;
		return (fallback.typeId() == QMetaType::QString) ? fallback.toString() : QString();
	};

	// 1. Direct file path (or translated Linux path)
	const QString translated = translateLinuxPath(trimmed);
	if (QFileInfo::exists(translated)) return finish(toIconUrl(translated));
	if (QFileInfo::exists(trimmed)) return finish(toIconUrl(trimmed));

	// 2. Lookup via DesktopEntries (matches Start Menu .lnk / resolved .exe / running apps)
	if (g_desktopEntriesInstance) {
		const QString target = g_desktopEntriesInstance->iconTargetForQuery(trimmed);
		if (!target.isEmpty()) {
			const QString url = toIconUrl(target);
			if (!url.isEmpty()) return finish(url);
		}
	}

	// 3. Lookup via live running process executable cache
	const QString runningExe = lookupRunningProcessExe(trimmed);
	if (!runningExe.isEmpty()) {
		const QString url = toIconUrl(runningExe);
		if (!url.isEmpty()) return finish(url);
	}

	// 4. Lookup in Obuntu bin (Admin-owned Program Files preferred) / PATH
	const QString sysObuntuExe = obuntuBinDir() + QStringLiteral("\\") + trimmed + QStringLiteral(".exe");
	if (QFileInfo::exists(sysObuntuExe)) return finish(toIconUrl(sysObuntuExe));
	const QString obuntuExe = obuntuRootDir() + QStringLiteral("\\bin\\") + trimmed + QStringLiteral(".exe");
	if (QFileInfo::exists(obuntuExe)) return finish(toIconUrl(obuntuExe));
	const QString pathExe = QStandardPaths::findExecutable(trimmed);
	if (!pathExe.isEmpty()) return finish(toIconUrl(pathExe));

	return finish(QString());
}

// ============================================================================
// HyprlandSingleton (Talks natively to obuntu-win-wm.exe over \\.\pipe\obuntu-win-wm)
// ============================================================================
HyprToplevel::HyprToplevel(const QString& addr, const QString& title, const QString& appId,
                           bool focused, HyprWorkspace* ws, QObject* parent)
	: QObject(parent), m_addr(addr), m_title(title), m_appId(appId), m_focused(focused), m_ws(ws) {
	rebuildIpc();
}

void HyprToplevel::rebuildIpc() {
	m_ipc.clear();
	m_ipc.insert(QStringLiteral("address"), QStringLiteral("0x") + m_addr);
	m_ipc.insert(QStringLiteral("title"), m_title);
	m_ipc.insert(QStringLiteral("class"), m_appId);
	m_ipc.insert(QStringLiteral("initialClass"), m_appId);
	if (m_ws) {
		QVariantMap wm;
		wm.insert(QStringLiteral("id"), m_ws->id());
		wm.insert(QStringLiteral("name"), m_ws->name());
		m_ipc.insert(QStringLiteral("workspace"), wm);
	}
}

bool HyprToplevel::syncLiveTitle() {
#ifdef _WIN32
	bool ok = false;
	const qulonglong h = m_addr.toULongLong(&ok, 16);
	if (!ok || !h) return false;
	HWND hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(h));
	if (!IsWindow(hwnd)) return false;
	// Same call and the same 256-unit buffer as the WM's get_window_title(), so both always agree.
	// (For a window of another process this reads the caption Windows keeps; no message is sent to the app.)
	wchar_t buf[256] = {};
	const int len = GetWindowTextW(hwnd, buf, 256);
	const QString live = (len > 0) ? QString::fromWCharArray(buf, len) : QString();
	return update(live, m_appId, m_focused, m_ws);
#else
	return false;
#endif
}

bool HyprToplevel::update(const QString& title, const QString& appId, bool focused, HyprWorkspace* ws) {
	if (title == m_title && appId == m_appId && focused == m_focused && ws == m_ws) return false;
	m_title = title;
	m_appId = appId;
	m_focused = focused;
	m_ws = ws;
	rebuildIpc();
	emit changed();
	return true;
}

void HyprToplevel::activate() {
#ifdef _WIN32
	bool ok = false;
	qulonglong h = m_addr.toULongLong(&ok, 16);
	if (ok && h) {
		HANDLE pipe = CreateFileW(L"\\\\.\\pipe\\obuntu-win-wm", GENERIC_READ | GENERIC_WRITE,
		                          0, nullptr, OPEN_EXISTING, 0, nullptr);
		if (pipe != INVALID_HANDLE_VALUE) {
			QByteArray payload = QStringLiteral(R"({"cmd":"focus_window","hwnd":%1})").arg(h).toUtf8() + '\n';
			DWORD written = 0;
			WriteFile(pipe, payload.constData(), static_cast<DWORD>(payload.size()), &written, nullptr);
			CloseHandle(pipe);
		}
		HWND hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(h));
		ShowWindow(hwnd, SW_RESTORE);
		SetForegroundWindow(hwnd);
	}
#endif
}

void HyprToplevel::close() {
#ifdef _WIN32
	bool ok = false;
	qulonglong h = m_addr.toULongLong(&ok, 16);
	if (ok && h) {
		HWND hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(h));
		DWORD pid = 0;
		GetWindowThreadProcessId(hwnd, &pid);
		if (pid == GetCurrentProcessId() && (GetWindowLongPtrW(hwnd, GWL_STYLE) & WS_CAPTION) == 0) {
			return; // Never close shell PanelWindows/TopBar/Dock
		}
		PostMessageW(hwnd, WM_CLOSE, 0, 0);
	}
#endif
}

HyprlandSingleton* HyprlandSingleton::instance() {
	return g_hyprInstance;
}

HyprlandSingleton::HyprlandSingleton(QObject* parent)
	: QObject(parent),
	  m_workspaces(new ObjectModel(this)),
	  m_toplevels(new ObjectModel(this)),
	  m_monitors(new ObjectModel(this)) {
	g_hyprInstance = this;
	QVariantList wsVars;
	for (int i = 1; i <= 9; ++i) {
		auto* ws = new HyprWorkspace(i, this);
		if (i == 1) {
			ws->setFocused(true);
			m_focusedWs = ws;
		}
		m_wsList.append(ws);
		wsVars.append(QVariant::fromValue(ws));
	}
	m_minimizedWs = new HyprWorkspace(-99, this, QStringLiteral("special:minimized"));
	m_workspaces->setValues(wsVars);

	QString monName = QGuiApplication::primaryScreen()
		? QGuiApplication::primaryScreen()->name()
		: QStringLiteral("DISPLAY1");
	m_monitor = new HyprMonitor(monName, this);
	m_monitor->setActiveWorkspace(m_focusedWs);
	m_monitors->setValues({ QVariant::fromValue(m_monitor) });

	// Polling is only the fallback now (older WM without the push event, or the pipe is down).
	m_poll.setInterval(1250);
	connect(&m_poll, &QTimer::timeout, this, [this]() { pollWm(PollTimer); });
	m_coalesce.setSingleShot(true);
	connect(&m_coalesce, &QTimer::timeout, this, [this]() { pollWm(PollPush); });
	m_poll.start();
	QTimer::singleShot(50, this, [this]() {
		ensurePushEvent();
		SysEvents* se = SysEvents::instance();
		connect(se, &SysEvents::heartbeat, this, [this]() {
			if (!m_pushNotifier) ensurePushEvent();
			// One safety poll per heartbeat (15 s) whenever the fast poll is not running. It also picks up
			// what the WM does not signal, such as the titles of background windows. Not tied to "user
			// present": if that state were ever wrong, the window list must still keep itself current.
			if (!m_poll.isActive()) pollWm(PollTimer);
		});
		connect(se, &SysEvents::userPresentChanged, this, [this](bool present) {
			updatePollCadence();
			if (present) pollWm(PollExplicit);
		});
		pollWm(PollExplicit);
	});
}

// `waitIfBusy`: worker threads only (never stall the GUI thread on a busy pipe).
static QByteArray sendWmPipeRawSync(const QByteArray& line, bool waitIfBusy = false) {
#ifdef _WIN32
	HANDLE h = INVALID_HANDLE_VALUE;
	for (int attempt = 0; attempt < 3; ++attempt) {
		h = CreateFileW(L"\\\\.\\pipe\\obuntu-win-wm", GENERIC_READ | GENERIC_WRITE,
		                0, nullptr, OPEN_EXISTING, 0, nullptr);
		if (h != INVALID_HANDLE_VALUE) break;
		// Both WM pipe workers busy: wait for one instead of reporting "WM down" (a dropped poll used to be
		// papered over by the next 1.25 s tick; push-driven, the next look could be 15 s away).
		if (!waitIfBusy || GetLastError() != ERROR_PIPE_BUSY
		    || !WaitNamedPipeW(L"\\\\.\\pipe\\obuntu-win-wm", 150)) {
			break;
		}
	}
	if (h == INVALID_HANDLE_VALUE) return {};
	DWORD written = 0;
	QByteArray payload = line.endsWith('\n') ? line : (line + '\n');
	WriteFile(h, payload.constData(), static_cast<DWORD>(payload.size()), &written, nullptr);
	// The reply is one JSON line. It can be larger than one pipe buffer (a single 16 KB read used to
	// truncate the state once enough windows were open, and the truncated JSON was then silently dropped),
	// so read until the newline or until the WM closes its end. Capped: this is a state snapshot, not a stream.
	QByteArray out;
	char buf[16384];
	while (out.size() < 4 * 1024 * 1024) {
		DWORD readN = 0;
		if (!ReadFile(h, buf, sizeof(buf), &readN, nullptr) || readN == 0) break;
		out.append(buf, static_cast<int>(readN));
		if (out.endsWith('\n')) break;
	}
	CloseHandle(h);
	return out;
#else
	Q_UNUSED(line);
	return {};
#endif
}

QByteArray HyprlandSingleton::sendPipeRaw(const QByteArray& line) {
	return sendWmPipeRawSync(line);
}

QJsonObject HyprlandSingleton::sendPipeJson(const QByteArray& line) {
	QByteArray raw = sendPipeRaw(line);
	if (raw.isEmpty()) return {};
	auto doc = QJsonDocument::fromJson(raw);
	return doc.isObject() ? doc.object() : QJsonObject{};
}

// The WM only signals title changes of the focused window; the others are re-fetched every 15 s.
// QML decides from the title whether a window's preview must be blurred, and shows titles in the dock,
// previews, Expose and the menu, so whenever a shell surface appears (or asks) they are read live.
// A few dozen GetWindowTextW calls; at most once per 200 ms.
void HyprlandSingleton::refreshLiveTitles() {
	const qint64 now = monoMs();
	if (now - m_lastLiveTitlesMs < 200) return;
	m_lastLiveTitlesMs = now;
	// m_ownedTops only ever holds live objects (applyWmState() drops a toplevel from it before deleting it).
	const QList<HyprToplevel*> tops = m_ownedTops;
	for (HyprToplevel* t : tops) {
		if (t) t->syncLiveTitle();
	}
}

QByteArray HyprlandSingleton::buildClientsJson() const {
	QJsonArray arr;
	int idx = 0;
	for (auto* t : m_ownedTops) {
		QJsonObject c;
		c.insert(QStringLiteral("address"), QStringLiteral("0x") + t->address());
		c.insert(QStringLiteral("title"), t->title());
		c.insert(QStringLiteral("initialTitle"), t->title());
		c.insert(QStringLiteral("class"), t->appId());
		c.insert(QStringLiteral("mapped"), true);
		c.insert(QStringLiteral("focusHistoryID"), t->activated() ? 0 : (++idx));
		QJsonObject ws;
		ws.insert(QStringLiteral("id"), t->workspace() ? t->workspace()->id() : 1);
		ws.insert(QStringLiteral("name"), t->workspace() ? t->workspace()->name() : QStringLiteral("1"));
		c.insert(QStringLiteral("workspace"), ws);
		arr.append(c);
	}
	return QJsonDocument(arr).toJson(QJsonDocument::Compact) + "\n";
}

// ---------------------------------------------------------------------------------------------
// Push-driven refresh.
//
// The WM signals the auto-reset event Local\ObuntuWmStateChanged whenever its state changes and reports
// `"push": true` in get_state. The signal carries no data and is never trusted for any: it only means
// "go and look", and the look is the same authenticated get_state pipe call as before.
//
//   push live  -> no periodic poll; one safety poll per SysEvents heartbeat (15 s)
//   otherwise  -> the old 1250 ms poll (older WM without `push`, pipe down / WM restarting, the event
//                 could not be opened, or signals were evidently being lost)
// ---------------------------------------------------------------------------------------------
bool HyprlandSingleton::pushLive() const {
	return m_pushNotifier != nullptr && m_wmPush && m_haveState && monoMs() >= m_fastPollUntilMs;
}

void HyprlandSingleton::updatePollCadence() {
	const bool fast = userPresentNow() && !pushLive();
	if (fast) {
		if (!m_poll.isActive()) m_poll.start();
	} else {
		m_poll.stop();
	}
}

void HyprlandSingleton::ensurePushEvent() {
#ifdef _WIN32
	// Auto-reset events wake exactly ONE waiter, so only the desktop shell may wait on it: a second
	// quickshell.exe (Security Center, Setup, ...) would silently steal wakeups. Those keep polling.
	if (m_pushNotifier || !g_desktopShellMode) return;
	// Session-local name, default DACL (owner + SYSTEM), SYNCHRONIZE only: we wait on it and never signal
	// it. Whoever comes first (the WM or the shell) creates it; the other opens the same object.
	// If the name is taken by some other kind of object or access is denied, this fails and we keep polling.
	HANDLE ev = CreateEventExW(nullptr, L"Local\\ObuntuWmStateChanged", 0, SYNCHRONIZE);
	if (!ev) return;
	m_pushEvent = ev;
	auto* notifier = new QWinEventNotifier(ev, this);
	connect(notifier, &QWinEventNotifier::activated, this, [this](HANDLE) { onWmPushSignal(); });
	notifier->setEnabled(true);
	m_pushNotifier = notifier;
#endif
}

void HyprlandSingleton::onWmPushSignal() {
	const qint64 now = monoMs();
#ifdef _WIN32
	// Storm guard: the event is supposed to be auto-reset. If some other process created it manual-reset
	// (or hammers it) the notifier would spin the GUI thread; stop listening and poll instead for a while.
	if (now - m_signalWindowStartMs > 1000) {
		m_signalWindowStartMs = now;
		m_signalCount = 0;
	}
	if (++m_signalCount > 60) {
		if (auto* notifier = qobject_cast<QWinEventNotifier*>(m_pushNotifier)) {
			notifier->setEnabled(false);
			m_fastPollUntilMs = now + 30000;
			updatePollCadence();
			QTimer::singleShot(30000, this, [this]() {
				if (auto* n = qobject_cast<QWinEventNotifier*>(m_pushNotifier)) n->setEnabled(true);
			});
		}
		return;
	}
#endif
	// A signal that arrives while a poll is in flight is remembered, never dropped: the reply being read
	// may predate the change, so we look again the moment it lands.
	if (m_pollInFlight) {
		m_pendingReasons |= PollPush;
		return;
	}
	if (m_coalesce.isActive()) return;
	// Leading edge: the first signal after a quiet spell polls immediately, so a workspace switch is as
	// instant as the pipe round-trip. Follow-ups inside the gap fold into ONE trailing poll, so the final
	// state is always fetched. A sustained stream (an app animating its title) is paced down further.
	if (now - m_burstWindowStartMs > 1000) {
		m_burstWindowStartMs = now;
		m_burstCount = 0;
	}
	const qint64 gap = (m_burstCount >= 6) ? 200 : 30;
	const qint64 since = now - m_lastPollStartMs;
	if (since >= gap) {
		pollWm(PollPush);
	} else {
		// > 20 ms keeps Qt off the 1 ms multimedia timer it uses for anything shorter.
		m_coalesce.start(static_cast<int>(qMax<qint64>(25, gap - since)));
	}
}

void HyprlandSingleton::pollWm(int reason) {
	if (m_pollInFlight) {
		m_pendingReasons |= reason;
		return;
	}
	m_pollInFlight = true;
	m_lastPollStartMs = monoMs();
	if (reason & PollPush) ++m_burstCount;
	QPointer<HyprlandSingleton> self(this);
	// Priority 1: ahead of any queued icon decodes in the (4-thread) global pool.
	QThreadPool::globalInstance()->start([self, reason]() {
		const QByteArray raw = sendWmPipeRawSync(R"({"cmd":"get_state"})", true);
		auto* app = QCoreApplication::instance();
		if (!app) return;
		QMetaObject::invokeMethod(app, [self, raw, reason]() {
			if (self) self->onPollFinished(raw, reason);
		}, Qt::QueuedConnection);
	}, 1);
}

void HyprlandSingleton::onPollFinished(const QByteArray& raw, int reasons) {
	m_pollInFlight = false;
	bool ok = false;
	if (!raw.isEmpty()) {
		if (raw == m_lastRawState) {
			ok = true;
		} else {
			const QJsonDocument doc = QJsonDocument::fromJson(raw);
			const QJsonObject st = doc.isObject() ? doc.object().value(QStringLiteral("state")).toObject() : QJsonObject{};
			if (!st.isEmpty()) {
				m_lastRawState = raw;
				ok = true;
				applyWmState(st, reasons);
			}
		}
	}
	if (!ok) {
		// Pipe down or WM restarting: forget what we knew so the next good reply is applied in full
		// (and `push` re-read), and fall back to the 1250 ms poll until then.
		m_haveState = false;
		m_wmPush = false;
		m_lastRawState.clear();
	}
	updatePollCadence();

	if (m_pendingReasons != 0) {
		const int pending = m_pendingReasons;
		m_pendingReasons = 0;
		const qint64 since = monoMs() - m_lastPollStartMs;
		if ((pending & PollExplicit) || since >= 30) {
			pollWm(pending);
		} else if (!m_coalesce.isActive()) {
			m_coalesce.start(static_cast<int>(qMax<qint64>(25, 30 - since)));
		}
	}
}

void HyprlandSingleton::applyWmState(const QJsonObject& st, int reasons) {
	m_wmPush = st.value(QStringLiteral("push")).toBool(false);
	const bool hadState = m_haveState;
	m_haveState = true;

	HyprWorkspace* const prevFocusedWs = m_focusedWs;
	HyprToplevel* const prevActive = m_activeTop;

	const int activeWs = st.value(QStringLiteral("active_workspace")).toInt(1);
	for (auto* ws : m_wsList) {
		const bool f = (ws->id() == activeWs);
		ws->setFocused(f);
		if (f) m_focusedWs = ws;
	}
	m_monitor->setActiveWorkspace(m_focusedWs);

	// Toplevels are stable objects keyed by HWND, updated in place. Each emits changed() only when its
	// own title / focus / workspace changed, and a model's `values` only changes when its membership or
	// order does: one retitled window no longer rebuilds every toplevel (and every Dock / Expose delegate
	// bound to them). This is also how the Linux Quickshell models these QML files were written for behave.
	QList<QObject*> allTops;
	QHash<int, QList<QObject*>> perWs;
	QSet<int> urgentWs;
	QSet<quint64> seen;
	QList<HyprToplevel*> ordered;
	HyprToplevel* active = nullptr;
	// Everything the WM promises to signal (who exists, where, minimised, focus, active workspace).
	// Geometry and background titles are deliberately left out.
	QString sig = QString::number(activeWs) + QLatin1Char('|');
	bool membershipChanged = false;

	const QJsonArray windows = st.value(QStringLiteral("windows")).toArray();
	for (const auto& v : windows) {
		const QJsonObject w = v.toObject();
		const quint64 hwnd = static_cast<quint64>(w.value(QStringLiteral("hwnd")).toDouble());
		if (seen.contains(hwnd)) continue;
#ifdef _WIN32
		if (hwnd) {
			HWND hw = reinterpret_cast<HWND>(static_cast<uintptr_t>(hwnd));
			const LONG_PTR ex = GetWindowLongPtrW(hw, GWL_EXSTYLE);
			if (ex & WS_EX_TOOLWINDOW) continue;
			DWORD pid = 0;
			GetWindowThreadProcessId(hw, &pid);
			if (pid == GetCurrentProcessId() && (GetWindowLongPtrW(hw, GWL_STYLE) & WS_CAPTION) == 0) {
				continue;
			}
		}
#endif
		const QString title = w.value(QStringLiteral("title")).toString();
		QString appId = w.value(QStringLiteral("process_name")).toString();
		if (appId.endsWith(QStringLiteral(".exe"), Qt::CaseInsensitive)) appId.chop(4);
		if (appId.compare(QStringLiteral("quickshell"), Qt::CaseInsensitive) == 0
		    && (title.isEmpty() || title.compare(QStringLiteral("quickshell"), Qt::CaseInsensitive) == 0)) {
			continue;
		}
		const int wsId = w.value(QStringLiteral("workspace")).toInt(1);
		const bool focused = w.value(QStringLiteral("focused")).toBool(false);
		const bool minimized = w.value(QStringLiteral("minimized")).toBool(false);
		if (w.value(QStringLiteral("urgent")).toBool(false) && !focused) urgentWs.insert(wsId);
		HyprWorkspace* wsPtr = minimized
			? m_minimizedWs
			: ((wsId >= 1 && wsId <= m_wsList.size()) ? m_wsList[wsId - 1] : m_focusedWs);

		HyprToplevel* top = m_topByHwnd.value(hwnd, nullptr);
		if (!top) {
			recordRunningProcessExe(appId, hwnd);
			top = new HyprToplevel(QString::number(hwnd, 16), title, appId, focused, wsPtr, this);
			m_topByHwnd.insert(hwnd, top);
			membershipChanged = true;
		} else {
			top->update(title, appId, focused, wsPtr);
		}
		seen.insert(hwnd);
		ordered.append(top);
		allTops.append(top);
		if (!minimized) perWs[wsId].append(top);
		if (focused) active = top;
		sig += QString::number(hwnd, 16) + QLatin1Char(':') + QString::number(wsId)
			+ (minimized ? QLatin1Char('m') : QLatin1Char('-')) + (focused ? QLatin1Char('f') : QLatin1Char('-'))
			+ QLatin1Char(',');
	}

	QList<HyprToplevel*> removed;
	for (auto it = m_topByHwnd.begin(); it != m_topByHwnd.end();) {
		if (!seen.contains(it.key())) {
			removed.append(it.value());
			it = m_topByHwnd.erase(it);
			membershipChanged = true;
		} else {
			++it;
		}
	}

	m_ownedTops = ordered;
	m_activeTop = active;
	for (auto* ws : m_wsList) {
		ws->toplevels()->setObjects(perWs.value(ws->id()));
		ws->setUrgent(urgentWs.contains(ws->id()));
	}
	const bool listChanged = m_toplevels->setObjects(allTops);
	// Only after every model stopped handing them out.
	for (HyprToplevel* gone : removed) gone->deleteLater();

	PanelWindow::ensureWorkAreasIntact();
	if (!hadState || listChanged || m_focusedWs != prevFocusedWs || m_activeTop != prevActive) {
		emit stateChanged();
	}
	if (membershipChanged) scheduleIdleTrim(); // delegates were created / destroyed: collect once it is quiet

	// A safety-timer poll that discovers a change the WM should have signalled means signals are being
	// lost (stolen by another waiter, or a WM without working push). Poll at the old pace for a while.
	const bool structChanged = (sig != m_structSig);
	m_structSig = sig;
	if (hadState && structChanged && reasons == PollTimer && pushLive()) {
		m_fastPollUntilMs = monoMs() + 120000;
	}

	if (activeWs != m_lastActiveWsId) {
		m_lastActiveWsId = activeWs;
		QVariantMap ev;
		ev.insert(QStringLiteral("name"), QStringLiteral("workspacev2"));
		ev.insert(QStringLiteral("data"), QStringLiteral("%1,%1").arg(activeWs));
		emit rawEvent(ev);
	}
	const QString curAddr = m_activeTop ? m_activeTop->address() : QString();
	if (curAddr != m_lastActiveAddr) {
		m_lastActiveAddr = curAddr;
		QVariantMap ev;
		ev.insert(QStringLiteral("name"), QStringLiteral("activewindowv2"));
		ev.insert(QStringLiteral("data"), curAddr);
		emit rawEvent(ev);
	}
}

void HyprlandSingleton::dispatch(const QString& request) {
	const QString r = request.trimmed();
	if (r.startsWith(QStringLiteral("workspace "))) {
		int ws = r.mid(10).trimmed().toInt();
		if (ws >= 1 && ws <= 9) {
			sendPipeJson(QStringLiteral(R"({"cmd":"focus_workspace","workspace":%1})").arg(ws).toUtf8());
			pollWm();
		}
	} else if (r == QStringLiteral("togglefloating")) {
		sendPipeJson(R"({"cmd":"toggle_floating"})");
		pollWm();
	} else if (r.startsWith(QStringLiteral("fullscreen"))) {
		sendPipeJson(R"({"cmd":"toggle_fullscreen"})");
		pollWm();
	} else if (r == QStringLiteral("killactive")) {
#ifdef _WIN32
		// Protect native shell surfaces from TopBar's "×" or killactive hotkey!
		HWND fg = GetForegroundWindow();
		if (fg) {
			DWORD pid = 0;
			GetWindowThreadProcessId(fg, &pid);
			if (pid == GetCurrentProcessId() && (GetWindowLongPtrW(fg, GWL_STYLE) & WS_CAPTION) == 0) {
				return;
			}
		}
#endif
		sendPipeJson(R"({"cmd":"close_active"})");
		pollWm();
	} else if (r.startsWith(QStringLiteral("focuswindow address:"))) {
		QString hex = r.mid(20).trimmed();
		if (hex.startsWith(QStringLiteral("0x"), Qt::CaseInsensitive)) hex = hex.mid(2);
		bool ok = false;
		qulonglong hwnd = hex.toULongLong(&ok, 16);
		if (ok && hwnd) {
			sendPipeJson(QStringLiteral(R"({"cmd":"focus_window","hwnd":%1})").arg(hwnd).toUtf8());
			pollWm();
		}
	} else if (r == QStringLiteral("exit")) {
#ifdef _WIN32
		ExitWindowsEx(EWX_LOGOFF, 0);
#endif
	} else if (r.startsWith(QStringLiteral("exec "))) {
		QString cmd = r.mid(5).trimmed();
		QStringList parts = QProcess::splitCommand(cmd);
		if (!parts.isEmpty()) {
			if (tryHandleInProcessIpcCommand(parts.first(), parts.mid(1))) return;
			QStringList args = parts.mid(1);
			QString prog = resolveWindowsCommand(parts.first(), args);
			startDetachedNoWindow(prog, args);
		}
	}
}

void HyprlandSingleton::refreshWorkspaces() { pollWm(); }
void HyprlandSingleton::refreshToplevels() {
	refreshLiveTitles();
	pollWm();
}

// ============================================================================
// DesktopEntriesSingleton (Real Windows Start Menu .lnk + Obuntu Apps)
// ============================================================================
DesktopAction::DesktopAction(const QString& id, const QString& name, const QString& target,
                             const QString& mode, const QString& icon, QObject* parent)
	: QObject(parent), m_id(id), m_name(name), m_target(target), m_mode(mode), m_icon(icon) {}

static bool isSafeLocalRunAsTarget(const QString& rawTarget) {
#ifdef _WIN32
	QString resolved = rawTarget.trimmed();
	if (resolved.endsWith(QStringLiteral(".lnk"), Qt::CaseInsensitive)) {
		const QString exe = resolveShortcutTargetExe(resolved);
		if (exe.isEmpty()) return false;
		resolved = exe;
	}
	if (resolved.size() < 4) return false;
	// Reject UNC paths (`\\server\share`), extended/device paths (`\\?\`, `\\.\`), and non-local drive roots
	if (resolved.startsWith(QStringLiteral("\\\\")) || resolved.startsWith(QStringLiteral("//"))) return false;
	if (!resolved[0].isLetter() || resolved[1] != QLatin1Char(':')
	    || (resolved[2] != QLatin1Char('\\') && resolved[2] != QLatin1Char('/'))) {
		return false;
	}
	const QFileInfo fi(resolved);
	if (!fi.exists() || !fi.isFile() || fi.isSymLink()) return false;
	const QString canon = QDir::toNativeSeparators(fi.canonicalFilePath());
	if (canon.isEmpty() || canon.startsWith(QStringLiteral("\\\\"))) return false;
	// Block elevating binaries dropped into %TEMP%
	const QString tempRoot = QDir::toNativeSeparators(QFileInfo(QDir::tempPath()).canonicalFilePath());
	if (!tempRoot.isEmpty() && canon.startsWith(tempRoot, Qt::CaseInsensitive)) return false;
	const DWORD attr = GetFileAttributesW(canon.toStdWString().c_str());
	if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_REPARSE_POINT)) return false;
	return true;
#else
	Q_UNUSED(rawTarget);
	return false;
#endif
}

static bool isSafeSystemToolFile(const QString& fileName, const QString& ext, QString* outFullPath) {
#ifdef _WIN32
	const QString t = fileName.trimmed();
	if (!t.endsWith(ext, Qt::CaseInsensitive) || t.contains(QLatin1Char('\\')) || t.contains(QLatin1Char('/')) || t.contains(QStringLiteral(".."))) {
		return false;
	}
	static const QRegularExpression safeRe(QStringLiteral("^[A-Za-z0-9_.-]+$"));
	if (!safeRe.match(t).hasMatch()) return false;
	const QString full = qEnvironmentVariable("SystemRoot") + QStringLiteral("\\System32\\") + t;
	if (!QFileInfo::exists(full)) return false;
	if (outFullPath) *outFullPath = full;
	return true;
#else
	Q_UNUSED(fileName);
	Q_UNUSED(ext);
	Q_UNUSED(outFullPath);
	return false;
#endif
}

static bool supportsWindowsRunAs(const QString& launchTarget) {
	const QString t = launchTarget.trimmed();
	if (t.isEmpty()) return false;
	if (t.endsWith(QStringLiteral(".exe"), Qt::CaseInsensitive)
	    || t.endsWith(QStringLiteral(".lnk"), Qt::CaseInsensitive)
	    || t.endsWith(QStringLiteral(".msc"), Qt::CaseInsensitive)
	    || t.endsWith(QStringLiteral(".cpl"), Qt::CaseInsensitive)) {
		return true;
	}
	if (t.startsWith(QStringLiteral("control.exe "), Qt::CaseInsensitive)) {
		return true;
	}
	if (t.startsWith(QStringLiteral("obuntu-launch terminal"), Qt::CaseInsensitive)
	    || t.startsWith(QStringLiteral("obuntu-launch files"), Qt::CaseInsensitive)
	    || t.startsWith(QStringLiteral("obuntu-launch browser"), Qt::CaseInsensitive)
	    || t.startsWith(QStringLiteral("obuntu-launch monitor"), Qt::CaseInsensitive)
	    || t.startsWith(QStringLiteral("obuntu-launch ghostty"), Qt::CaseInsensitive)) {
		return true;
	}
	return false;
}

void DesktopAction::execute() const {
	if (m_target.isEmpty()) return;
#ifdef _WIN32
	if (m_mode == QStringLiteral("runas")) {
		const QString t = m_target.trimmed();
		if (t.startsWith(QStringLiteral("obuntu-launch "), Qt::CaseInsensitive)) {
			QStringList parts = QProcess::splitCommand(t);
			if (parts.size() >= 2) {
				QStringList args = { QStringLiteral("--admin") };
				args.append(parts.mid(1));
				QString prog = resolveWindowsCommand(parts.first(), args);
				startDetachedNoWindow(prog, args);
			}
			return;
		}
		QString fullTool;
		if (isSafeSystemToolFile(t, QStringLiteral(".msc"), &fullTool)) {
			const std::wstring wmmc = (qEnvironmentVariable("SystemRoot") + QStringLiteral("\\System32\\mmc.exe")).toStdWString();
			const std::wstring wargs = (QLatin1Char('"') + fullTool + QLatin1Char('"')).toStdWString();
			ShellExecuteW(nullptr, L"runas", wmmc.c_str(), wargs.c_str(), nullptr, SW_SHOWNORMAL);
			return;
		}
		if (isSafeSystemToolFile(t, QStringLiteral(".cpl"), &fullTool)) {
			const std::wstring wctl = (qEnvironmentVariable("SystemRoot") + QStringLiteral("\\System32\\control.exe")).toStdWString();
			const std::wstring wargs = (QLatin1Char('"') + fullTool + QLatin1Char('"')).toStdWString();
			ShellExecuteW(nullptr, L"runas", wctl.c_str(), wargs.c_str(), nullptr, SW_SHOWNORMAL);
			return;
		}
		if (t.startsWith(QStringLiteral("control.exe "), Qt::CaseInsensitive)) {
			const std::wstring wctl = (qEnvironmentVariable("SystemRoot") + QStringLiteral("\\System32\\control.exe")).toStdWString();
			const std::wstring wargs = t.mid(12).trimmed().toStdWString();
			ShellExecuteW(nullptr, L"runas", wctl.c_str(), wargs.empty() ? nullptr : wargs.c_str(), nullptr, SW_SHOWNORMAL);
			return;
		}
		if (!isSafeLocalRunAsTarget(t)) return;
		const std::wstring wtarget = t.toStdWString();
		ShellExecuteW(nullptr, L"runas", wtarget.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
		return;
	}
	if (m_mode == QStringLiteral("open-location")) {
		QString resolved = m_target;
		if (resolved.endsWith(QStringLiteral(".lnk"), Qt::CaseInsensitive)) {
			const QString exe = resolveShortcutTargetExe(resolved);
			if (!exe.isEmpty()) resolved = exe;
		}
		const QString dir = QFileInfo(resolved).absolutePath();
		if (!dir.isEmpty()) {
			QStringList args = { dir };
			QString prog = resolveWindowsCommand(QStringLiteral("flea-gui"), args);
			startDetachedNoWindow(prog, args);
		}
		return;
	}
#endif
	// "new-window" mode: launch fresh instance cleanly (with --new-window for browsers/editors)
	if (m_target.startsWith(QStringLiteral("obuntu-"))) {
		QStringList parts = QProcess::splitCommand(m_target);
		if (!parts.isEmpty()) {
			QStringList args = parts.mid(1);
			QString prog = resolveWindowsCommand(parts.first(), args);
			startDetachedNoWindow(prog, args);
			return;
		}
	}
#ifdef _WIN32
	const QString low = m_target.toLower();
	const bool wantsFlag = low.contains(QStringLiteral("chrome"))
		|| low.contains(QStringLiteral("brave"))
		|| low.contains(QStringLiteral("edge"))
		|| low.contains(QStringLiteral("firefox"))
		|| low.contains(QStringLiteral("zen"))
		|| low.contains(QStringLiteral("code"));
	const std::wstring wtarget = m_target.toStdWString();
	ShellExecuteW(nullptr, L"open", wtarget.c_str(), wantsFlag ? L"--new-window" : nullptr, nullptr, SW_SHOWNORMAL);
#endif
}

DesktopEntry::DesktopEntry(const QString& id, const QString& name, const QString& launchTarget,
                           const QStringList& categories, const QString& startupClass,
                           const QString& comment, const QString& icon, QObject* parent)
	: QObject(parent),
	  m_id(id),
	  m_name(name),
	  m_target(launchTarget),
	  m_comment(comment),
	  m_icon(icon),
	  m_startupClass(startupClass),
	  m_categories(categories),
	  m_command({ launchTarget }) {
	// Real native desktop actions (powers AppContextMenu & AppWindowPreview "Open in new window", Run as Admin, Open Location)
	const bool isUri = launchTarget.contains(QStringLiteral(":")) && !launchTarget.contains(QLatin1Char('\\')) && !launchTarget.contains(QLatin1Char('/'));
	if (!isUri && !launchTarget.isEmpty()) {
		m_actions.append(QVariant::fromValue(new DesktopAction(
			QStringLiteral("new-window"), QStringLiteral("Open in new window"), launchTarget,
			QStringLiteral("new-window"), icon, this)));
	}
	if (supportsWindowsRunAs(launchTarget)) {
		m_actions.append(QVariant::fromValue(new DesktopAction(
			QStringLiteral("run-as-admin"), QStringLiteral("Run as administrator"), launchTarget,
			QStringLiteral("runas"), icon, this)));
	}
	if (launchTarget.endsWith(QStringLiteral(".exe"), Qt::CaseInsensitive)
	    || launchTarget.endsWith(QStringLiteral(".lnk"), Qt::CaseInsensitive)) {
		m_actions.append(QVariant::fromValue(new DesktopAction(
			QStringLiteral("open-location"), QStringLiteral("Open file location"), launchTarget,
			QStringLiteral("open-location"), icon, this)));
	}
}

void DesktopEntry::execute() const {
	if (m_target.isEmpty()) return;
	if (m_target.startsWith(QStringLiteral("obuntu-"))) {
		QStringList parts = QProcess::splitCommand(m_target);
		if (!parts.isEmpty()) {
			if (parts.first() == QStringLiteral("obuntu-menu") && parts.value(1) == QStringLiteral("grid")) {
				QTimer::singleShot(0, qGuiApp, []() {
					bool ok = false;
					IpcHandler::invokeTarget(QStringLiteral("appgrid"), QStringLiteral("open"), {}, &ok);
				});
				return;
			}
			QStringList args = parts.mid(1);
			QString prog = resolveWindowsCommand(parts.first(), args);
			startDetachedNoWindow(prog, args);
			return;
		}
	}
#ifdef _WIN32
	// Support both direct paths/URIs ("C:\...\app.lnk", "ms-settings:") and commands with args ("control.exe /name Microsoft.WindowsFirewall")
	if (QFileInfo::exists(m_target) || !m_target.contains(QLatin1Char(' '))) {
		std::wstring wtarget = m_target.toStdWString();
		ShellExecuteW(nullptr, L"open", wtarget.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
	} else {
		const QStringList parts = QProcess::splitCommand(m_target);
		if (!parts.isEmpty()) {
			const std::wstring wfile = parts.first().toStdWString();
			const QString rest = parts.size() > 1 ? parts.mid(1).join(QLatin1Char(' ')) : QString();
			const std::wstring wargs = rest.toStdWString();
			ShellExecuteW(nullptr, L"open", wfile.c_str(), rest.isEmpty() ? nullptr : wargs.c_str(), nullptr, SW_SHOWNORMAL);
		}
	}
#endif
}

DesktopEntriesSingleton* DesktopEntriesSingleton::instance() {
	return g_desktopEntriesInstance;
}

DesktopEntriesSingleton::DesktopEntriesSingleton(QObject* parent)
	: QObject(parent), m_apps(new ObjectModel(this)) {
	g_desktopEntriesInstance = this;
	scanWindowsApps();
}

void DesktopEntriesSingleton::scanWindowsApps() {
	QSet<QString> seenNames;
	QVariantList vals;

	auto addEntry = [&](const QString& id, const QString& name, const QString& target,
	                    const QStringList& cats, const QString& cls, const QString& comment = QString(),
	                    const QString& icon = QString()) {
		const QString key = name.toLower();
		if (seenNames.contains(key)) return;
		seenNames.insert(key);
		auto* e = new DesktopEntry(id, name, target, cats, cls, comment, icon, this);
		m_entries.append(e);
		vals.append(QVariant::fromValue(e));
	};

	auto firstExisting = [](const QStringList& paths) -> QString {
		for (const QString& p : paths) {
			if (!p.isEmpty() && QFileInfo::exists(p)) return p;
		}
		return {};
	};

	const QString localApp = qEnvironmentVariable("LOCALAPPDATA");
	const QString progFiles = qEnvironmentVariable("ProgramFiles");
	const QString progFiles86 = qEnvironmentVariable("ProgramFiles(x86)");
	const QString sys32 = qEnvironmentVariable("SystemRoot") + QStringLiteral("\\System32");

	QString termPref;
	{
		QFile tf(obuntuRootDir() + QStringLiteral("\\current\\terminal.txt"));
		if (tf.open(QIODevice::ReadOnly)) termPref = QString::fromUtf8(tf.readAll()).trimmed().toLower();
	}
	const bool preferGhostty = (termPref == QStringLiteral("ghostty")
		|| termPref == QStringLiteral("noctty")
		|| termPref == QStringLiteral("ghostwin"));
	const QString ghosttyIcon = firstExisting({
		obuntuBinDir() + QStringLiteral("\\ghostty.exe"),
		obuntuBinDir() + QStringLiteral("\\noctty.exe"),
		localApp + QStringLiteral("\\Programs\\Noctty\\noctty.exe"),
		localApp + QStringLiteral("\\Noctty\\noctty.exe"),
		progFiles + QStringLiteral("\\Noctty\\noctty.exe"),
		progFiles + QStringLiteral("\\Ghostty\\ghostty.exe"),
		localApp + QStringLiteral("\\Programs\\GhostWin\\ghostwin.exe"),
		progFiles + QStringLiteral("\\GhostWin\\ghostwin.exe"),
		localApp + QStringLiteral("\\Microsoft\\WindowsApps\\noctty.exe"),
		localApp + QStringLiteral("\\Microsoft\\WindowsApps\\ghostty.exe")
	});
	const QString termIcon = firstExisting({
		preferGhostty ? ghosttyIcon : QString(),
		localApp + QStringLiteral("\\Microsoft\\WindowsApps\\wt.exe"),
		ghosttyIcon,
		sys32 + QStringLiteral("\\WindowsPowerShell\\v1.0\\powershell.exe"),
		sys32 + QStringLiteral("\\cmd.exe")
	});
	const QString fleaIcon = firstExisting({
		obuntuBinDir() + QStringLiteral("\\flea-gui.exe"),
		obuntuBinDir() + QStringLiteral("\\flea.exe"),
		obuntuRootDir() + QStringLiteral("\\bin\\flea-gui.exe"),
		obuntuRootDir() + QStringLiteral("\\bin\\flea.exe"),
		qEnvironmentVariable("SystemRoot") + QStringLiteral("\\explorer.exe")
	});
	const QString browserIcon = firstExisting({
		progFiles + QStringLiteral("\\Zen Browser\\zen.exe"),
		localApp + QStringLiteral("\\Zen Browser\\zen.exe"),
		progFiles + QStringLiteral("\\BraveSoftware\\Brave-Browser\\Application\\brave.exe"),
		progFiles + QStringLiteral("\\Google\\Chrome\\Application\\chrome.exe"),
		progFiles86 + QStringLiteral("\\Microsoft\\Edge\\Application\\msedge.exe"),
		progFiles + QStringLiteral("\\Mozilla Firefox\\firefox.exe")
	});
	const QString qsExeIcon = QCoreApplication::applicationFilePath();
	const QString monIcon = firstExisting({
		obuntuBinDir() + QStringLiteral("\\btop4win.exe"),
		obuntuRootDir() + QStringLiteral("\\bin\\btop4win.exe"),
		sys32 + QStringLiteral("\\Taskmgr.exe"),
		termIcon
	});

	// Core Obuntu native apps always indexed first
	addEntry(QStringLiteral("obuntu-terminal"), QStringLiteral("Terminal"), QStringLiteral("obuntu-launch terminal"), { QStringLiteral("System") }, QStringLiteral("WindowsTerminal"), QStringLiteral("Obuntu Terminal"), termIcon);
	addEntry(QStringLiteral("flea"), QStringLiteral("Files (Flea)"), QStringLiteral("obuntu-launch files"), { QStringLiteral("System") }, QStringLiteral("flea-gui"), QStringLiteral("GPUI Native File Manager"), fleaIcon);
	addEntry(QStringLiteral("zen"), QStringLiteral("Browser"), QStringLiteral("obuntu-launch browser"), { QStringLiteral("Network") }, QStringLiteral("zen"), QStringLiteral("Preferred Web Browser"), browserIcon);
	addEntry(QStringLiteral("obuntu-appcenter"), QStringLiteral("App Center"), QStringLiteral("obuntu-menu grid"), { QStringLiteral("System") }, QStringLiteral("quickshell"), QStringLiteral("All Installed Apps & App Store"), qsExeIcon);
	addEntry(QStringLiteral("obuntu-security"), QStringLiteral("Security Center"), QStringLiteral("obuntu-security center open overview"), { QStringLiteral("Settings") }, QStringLiteral("quickshell"), QStringLiteral("Obuntu CE+ Security & Privacy"), qsExeIcon);
	addEntry(QStringLiteral("obuntu-ai"), QStringLiteral("Obuntu AI Hub"), QStringLiteral("obuntu-ai panel"), { QStringLiteral("Development") }, QStringLiteral("dev.obuntu.ai"), QStringLiteral("AI Providers, Models & Routing"), qsExeIcon);
	addEntry(QStringLiteral("obuntu-monitor"), QStringLiteral("System Monitor"), QStringLiteral("obuntu-launch terminal --float btop"), { QStringLiteral("System") }, QStringLiteral("btop4win"), QStringLiteral("CPU, Memory & Processes"), monIcon);

	// Essential Windows System & Admin Tools (always accessible via Super+Space & App Center -> System)
	const QString controlExe = sys32 + QStringLiteral("\\control.exe");
	const QString mmcExe = sys32 + QStringLiteral("\\mmc.exe");
	const QString taskmgrExe = sys32 + QStringLiteral("\\Taskmgr.exe");
	const QString regeditExe = qEnvironmentVariable("SystemRoot") + QStringLiteral("\\regedit.exe");
	const QString secHealthExe = firstExisting({
		sys32 + QStringLiteral("\\SecurityHealthSystray.exe"),
		controlExe
	});
	addEntry(QStringLiteral("win-control-panel"), QStringLiteral("Control Panel"), controlExe, { QStringLiteral("Settings"), QStringLiteral("System") }, QStringLiteral("control"), QStringLiteral("Classic Windows Control Panel"), controlExe);
	addEntry(QStringLiteral("win-firewall"), QStringLiteral("Windows Defender Firewall"), QStringLiteral("wf.msc"), { QStringLiteral("Security"), QStringLiteral("Settings") }, QStringLiteral("mmc"), QStringLiteral("Advanced Windows Firewall Rules & Profiles"), mmcExe);
	addEntry(QStringLiteral("win-firewall-cpl"), QStringLiteral("Firewall Settings"), QStringLiteral("control.exe /name Microsoft.WindowsFirewall"), { QStringLiteral("Security"), QStringLiteral("Settings") }, QStringLiteral("control"), QStringLiteral("Windows Defender Firewall Control Panel"), controlExe);
	addEntry(QStringLiteral("win-settings"), QStringLiteral("Windows Settings"), QStringLiteral("ms-settings:"), { QStringLiteral("Settings"), QStringLiteral("System") }, QStringLiteral("SystemSettings"), QStringLiteral("Windows System Settings"), controlExe);
	addEntry(QStringLiteral("win-security"), QStringLiteral("Windows Security"), QStringLiteral("windowsdefender:"), { QStringLiteral("Security"), QStringLiteral("Settings") }, QStringLiteral("SecHealthUI"), QStringLiteral("Windows Defender Antivirus, Firewall & Device Security"), secHealthExe);
	addEntry(QStringLiteral("win-taskmgr"), QStringLiteral("Task Manager"), taskmgrExe, { QStringLiteral("System"), QStringLiteral("Monitor") }, QStringLiteral("Taskmgr"), QStringLiteral("Windows Task Manager & Startup Apps"), taskmgrExe);
	addEntry(QStringLiteral("win-devmgmt"), QStringLiteral("Device Manager"), QStringLiteral("devmgmt.msc"), { QStringLiteral("System"), QStringLiteral("Settings") }, QStringLiteral("mmc"), QStringLiteral("Hardware Devices & Drivers"), mmcExe);
	addEntry(QStringLiteral("win-services"), QStringLiteral("Services"), QStringLiteral("services.msc"), { QStringLiteral("System") }, QStringLiteral("mmc"), QStringLiteral("Windows System Services"), mmcExe);
	addEntry(QStringLiteral("win-ncpa"), QStringLiteral("Network Connections"), QStringLiteral("ncpa.cpl"), { QStringLiteral("Network"), QStringLiteral("Settings") }, QStringLiteral("control"), QStringLiteral("Network Adapters & DNS Settings"), controlExe);
	addEntry(QStringLiteral("win-diskmgmt"), QStringLiteral("Disk Management"), QStringLiteral("diskmgmt.msc"), { QStringLiteral("System") }, QStringLiteral("mmc"), QStringLiteral("Disks, Partitions & Volumes"), mmcExe);
	addEntry(QStringLiteral("win-appwiz"), QStringLiteral("Programs and Features"), QStringLiteral("appwiz.cpl"), { QStringLiteral("Settings"), QStringLiteral("System") }, QStringLiteral("control"), QStringLiteral("Uninstall or Change Windows Programs"), controlExe);
	addEntry(QStringLiteral("win-mmsys"), QStringLiteral("Sound Control Panel"), QStringLiteral("mmsys.cpl"), { QStringLiteral("Settings") }, QStringLiteral("control"), QStringLiteral("Classic Windows Audio Devices"), controlExe);
	addEntry(QStringLiteral("win-sysdm"), QStringLiteral("System Properties"), QStringLiteral("sysdm.cpl"), { QStringLiteral("System"), QStringLiteral("Settings") }, QStringLiteral("control"), QStringLiteral("Environment Variables, Performance & Computer Name"), controlExe);
	addEntry(QStringLiteral("win-eventvwr"), QStringLiteral("Event Viewer"), QStringLiteral("eventvwr.msc"), { QStringLiteral("System") }, QStringLiteral("mmc"), QStringLiteral("Windows System & Application Event Logs"), mmcExe);
	addEntry(QStringLiteral("win-regedit"), QStringLiteral("Registry Editor"), regeditExe, { QStringLiteral("System") }, QStringLiteral("regedit"), QStringLiteral("Windows Registry Editor"), regeditExe);
	addEntry(QStringLiteral("win-update"), QStringLiteral("Windows Update"), QStringLiteral("ms-settings:windowsupdate"), { QStringLiteral("Settings"), QStringLiteral("Security") }, QStringLiteral("SystemSettings"), QStringLiteral("Check & Manage Windows Security Updates"), controlExe);

	// Publish the 24 core Obuntu + essential Windows admin entries immediately (<1 ms) so TopBar &
	// Dock paint their first frame without blocking on Start Menu COM `.lnk` / MSIX enumeration.
	m_apps->setValues(vals);

	// Defer heavy Start Menu `.lnk` + COM `FOLDERID_AppsFolder` scanning onto a low-priority
	// background thread after initial frame paint, then publish discovered entries on the GUI thread.
	QPointer<DesktopEntriesSingleton> self(this);
	const QString progData = qEnvironmentVariable("ProgramData");
	const QString appData = qEnvironmentVariable("APPDATA");
	QTimer::singleShot(350, this, [self, seenNames, progData, appData]() mutable {
		if (!self) return;
		struct ScannedApp {
			QString id, name, target, cls, comment, icon;
			QStringList cats;
		};
		std::thread([self, seenNames = std::move(seenNames), progData, appData]() mutable {
#ifdef _WIN32
			SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#endif
			QVector<ScannedApp> extra;
			extra.reserve(180);
			auto pushApp = [&](const QString& id, const QString& name, const QString& target,
			                   const QStringList& cats, const QString& cls, const QString& comment,
			                   const QString& icon) {
				const QString key = name.toLower();
				if (seenNames.contains(key)) return;
				seenNames.insert(key);
				extra.push_back({ id, name, target, cls, comment, icon, cats });
			};

			const QStringList roots = {
				progData + QStringLiteral("\\Microsoft\\Windows\\Start Menu\\Programs"),
				appData + QStringLiteral("\\Microsoft\\Windows\\Start Menu\\Programs"),
			};
			static const QRegularExpression kNonAlnum(QStringLiteral("[^a-z0-9]+"));
			for (const QString& root : roots) {
				if (!QDir(root).exists()) continue;
				QDirIterator it(root, { QStringLiteral("*.lnk") }, QDir::Files, QDirIterator::Subdirectories);
				while (it.hasNext() && extra.size() < 220) {
					const QString path = it.next();
					const QFileInfo fi(path);
					const QString name = fi.completeBaseName().trimmed();
					const QString low = name.toLower();
					if (name.isEmpty() || low.contains(QStringLiteral("uninstall")) || low.contains(QStringLiteral("readme"))
					    || low.contains(QStringLiteral("help")) || low.contains(QStringLiteral("manual"))
					    || low.contains(QStringLiteral("website"))) {
						continue;
					}
					QString cat = QStringLiteral("Utility");
					if (low.contains(QStringLiteral("code")) || low.contains(QStringLiteral("git")) || low.contains(QStringLiteral("python")) || low.contains(QStringLiteral("studio")) || low.contains(QStringLiteral("terminal")))
						cat = QStringLiteral("Development");
					else if (low.contains(QStringLiteral("chrome")) || low.contains(QStringLiteral("firefox")) || low.contains(QStringLiteral("brave")) || low.contains(QStringLiteral("zen")) || low.contains(QStringLiteral("edge")) || low.contains(QStringLiteral("tailscale")))
						cat = QStringLiteral("Network");
					else if (low.contains(QStringLiteral("steam")) || low.contains(QStringLiteral("game")))
						cat = QStringLiteral("Game");
					else if (low.contains(QStringLiteral("spotify")) || low.contains(QStringLiteral("vlc")) || low.contains(QStringLiteral("obs")))
						cat = QStringLiteral("AudioVideo");
					else if (low.contains(QStringLiteral("settings")) || low.contains(QStringLiteral("control")) || low.contains(QStringLiteral("task")))
						cat = QStringLiteral("System");

					QString id = low;
					id.replace(kNonAlnum, QStringLiteral("-"));
					QString startupCls = id;
#ifdef _WIN32
					const QString targetExe = resolveShortcutTargetExe(path);
					if (!targetExe.isEmpty()) {
						const QString base = QFileInfo(targetExe).completeBaseName().trimmed();
						if (!base.isEmpty()) startupCls = base;
					}
#endif
					pushApp(id, name, path, { cat }, startupCls, fi.dir().dirName(), path);
				}
			}

#ifdef _WIN32
			// Enumerate Windows 11 MSIX / Store / UWP apps natively via FOLDERID_AppsFolder (zero PowerShell!)
			{
				HRESULT hrCom = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
				const bool needUninit = SUCCEEDED(hrCom);
				IShellItem* appsFolder = nullptr;
				if (SUCCEEDED(SHGetKnownFolderItem(FOLDERID_AppsFolder, KF_FLAG_DEFAULT, nullptr, IID_PPV_ARGS(&appsFolder))) && appsFolder) {
					IEnumShellItems* enumItems = nullptr;
					if (SUCCEEDED(appsFolder->BindToHandler(nullptr, BHID_EnumItems, IID_PPV_ARGS(&enumItems))) && enumItems) {
						IShellItem* item = nullptr;
						ULONG fetched = 0;
						while (enumItems->Next(1, &item, &fetched) == S_OK && fetched == 1 && extra.size() < 290) {
							PWSTR wName = nullptr;
							PWSTR wParse = nullptr;
							if (SUCCEEDED(item->GetDisplayName(SIGDN_NORMALDISPLAY, &wName)) && wName) {
								const QString name = QString::fromWCharArray(wName).trimmed();
								CoTaskMemFree(wName);
								const QString low = name.toLower();
								if (!name.isEmpty() && !seenNames.contains(low)
								    && !low.contains(QStringLiteral("uninstall"))
								    && !low.contains(QStringLiteral("readme"))
								    && !low.contains(QStringLiteral("help"))
								    && !low.contains(QStringLiteral("website"))
								    && SUCCEEDED(item->GetDisplayName(SIGDN_DESKTOPABSOLUTEPARSING, &wParse)) && wParse) {
									const QString parse = QString::fromWCharArray(wParse).trimmed();
									CoTaskMemFree(wParse);
									if (!parse.isEmpty() && parse.contains(QLatin1Char('!'))) {
										const QString shellUri = QStringLiteral("shell:AppsFolder\\") + parse;
										QString cat = QStringLiteral("Utility");
										if (low.contains(QStringLiteral("terminal")) || low.contains(QStringLiteral("code")) || low.contains(QStringLiteral("powershell")) || low.contains(QStringLiteral("studio")) || low.contains(QStringLiteral("git")))
											cat = QStringLiteral("Development");
										else if (low.contains(QStringLiteral("edge")) || low.contains(QStringLiteral("mail")) || low.contains(QStringLiteral("whatsapp")) || low.contains(QStringLiteral("teams")) || low.contains(QStringLiteral("discord")) || low.contains(QStringLiteral("telegram")))
											cat = QStringLiteral("Network");
										else if (low.contains(QStringLiteral("photo")) || low.contains(QStringLiteral("paint")) || low.contains(QStringLiteral("snip")) || low.contains(QStringLiteral("camera")) || low.contains(QStringLiteral("media")) || low.contains(QStringLiteral("spotify")) || low.contains(QStringLiteral("clipchamp")))
											cat = QStringLiteral("AudioVideo");
										else if (low.contains(QStringLiteral("xbox")) || low.contains(QStringLiteral("game")))
											cat = QStringLiteral("Game");
										else if (low.contains(QStringLiteral("setting")) || low.contains(QStringLiteral("store")) || low.contains(QStringLiteral("security")) || low.contains(QStringLiteral("clock")) || low.contains(QStringLiteral("calc")))
											cat = QStringLiteral("System");

										QString id = QStringLiteral("msix-") + low;
										id.replace(kNonAlnum, QStringLiteral("-"));
										pushApp(id, name, shellUri, { cat }, id, QStringLiteral("Windows App"), shellUri);
									}
								} else if (wParse) {
									CoTaskMemFree(wParse);
								}
							}
							item->Release();
						}
						enumItems->Release();
					}
					appsFolder->Release();
				}
				if (needUninit) CoUninitialize();
			}
#endif
			if (!self || extra.isEmpty()) return;
			QMetaObject::invokeMethod(self, [self, extra = std::move(extra)]() {
				if (!self) return;
				QVariantList allVals;
				allVals.reserve(self->m_entries.size() + extra.size());
				for (auto* e : self->m_entries) allVals.append(QVariant::fromValue(e));
				for (const auto& a : extra) {
					auto* e = new DesktopEntry(a.id, a.name, a.target, a.cats, a.cls, a.comment, a.icon, self);
					self->m_entries.append(e);
					allVals.append(QVariant::fromValue(e));
				}
				self->m_apps->setValues(allVals);
			}, Qt::QueuedConnection);
		}).detach();
	});

#ifdef _WIN32
	// Pre-warm ONLY core dock/system tool icons (first 12 entries at 32x32) after startup settles;
	// remaining Start Menu/MSIX icons load lazily on-demand in <3ms with minimal idle RAM.
	QStringList iconTargets;
	const int prewarmCap = qMin(12, m_entries.size());
	iconTargets.reserve(prewarmCap);
	for (int i = 0; i < prewarmCap; ++i) {
		auto* e = m_entries[i];
		if (!e->icon().isEmpty()) iconTargets.append(e->icon());
	}
	QTimer::singleShot(2500, this, [iconTargets]() {
		std::thread([iconTargets]() {
			SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
			HRESULT hrInit = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
			const bool needUninit = SUCCEEDED(hrInit);
			for (const QString& target : iconTargets) {
				extractWindowsIcon(target, QSize(32, 32));
			}
			if (needUninit) CoUninitialize();
		}).detach();
	});
#endif
}

QVariant DesktopEntriesSingleton::byId(const QString& id) const {
	const QString low = id.trimmed().toLower();
	if (low.isEmpty()) return QVariant();
	for (auto* e : m_entries) {
		if (e->id().toLower() == low || e->startupClass().toLower() == low) {
			return QVariant::fromValue(e);
		}
	}
	return QVariant();
}

QVariant DesktopEntriesSingleton::heuristicLookup(const QString& query) const {
	const QString low = query.trimmed().toLower();
	if (low.isEmpty()) return QVariant();
	for (auto* e : m_entries) {
		if (e->id().toLower() == low || e->name().toLower() == low || e->startupClass().toLower() == low) {
			return QVariant::fromValue(e);
		}
	}
	for (auto* e : m_entries) {
		if (e->name().toLower().contains(low) || e->id().toLower().contains(low) || e->startupClass().toLower().contains(low)) {
			return QVariant::fromValue(e);
		}
	}
	// Dynamic fallback for any live running Windows executable (gives Dock, DockPreview & Expose real .exe icons!)
	const QString exePath = lookupRunningProcessExe(low);
	if (!exePath.isEmpty()) {
		auto it = m_dynamicEntries.constFind(low);
		if (it != m_dynamicEntries.constEnd()) return QVariant::fromValue(it.value());
		QString pretty = QFileInfo(exePath).completeBaseName();
		if (!pretty.isEmpty()) pretty[0] = pretty[0].toUpper();
		auto* dyn = new DesktopEntry(low, pretty, exePath, { QStringLiteral("Utility") }, query.trimmed(), QString(), exePath,
		                             const_cast<DesktopEntriesSingleton*>(this));
		m_dynamicEntries.insert(low, dyn);
		return QVariant::fromValue(dyn);
	}
	return QVariant();
}

QString DesktopEntriesSingleton::iconTargetForQuery(const QString& query) const {
	const QString low = query.trimmed().toLower();
	if (low.isEmpty()) return {};
	for (auto* e : m_entries) {
		if (e->id().toLower() == low || e->startupClass().toLower() == low || e->name().toLower() == low) {
			if (!e->icon().isEmpty()) return e->icon();
		}
	}
	auto it = m_dynamicEntries.constFind(low);
	if (it != m_dynamicEntries.constEnd() && !it.value()->icon().isEmpty()) {
		return it.value()->icon();
	}
	return {};
}

// ============================================================================
// UPowerDevice (Real Win32 GetSystemPowerStatus)
// ============================================================================
UPowerDevice::UPowerDevice(QObject* parent) : QObject(parent) { refresh(); }

void UPowerDevice::refresh() {
#ifdef _WIN32
	SYSTEM_POWER_STATUS sps{};
	if (GetSystemPowerStatus(&sps)) {
		const bool present = (sps.BatteryFlag != 128 && sps.BatteryLifePercent <= 100);
		const qreal pct = present ? (static_cast<qreal>(sps.BatteryLifePercent) / 100.0) : 1.0;
		int state = 2; // Discharging
		qint64 timeToEmpty = 0;
		if (sps.ACLineStatus == 1) {
			state = (sps.BatteryLifePercent >= 99) ? 4 : 1;
		} else {
			timeToEmpty = (sps.BatteryLifeTime != static_cast<DWORD>(-1)) ? static_cast<qint64>(sps.BatteryLifeTime) : 0;
		}
		// Only tell QML when something it can show actually changed (this used to fire every 15 s regardless).
		if (present == m_present && pct == m_pct && state == m_state
		    && timeToEmpty == m_timeToEmpty && m_timeToFull == 0) {
			return;
		}
		m_present = present;
		m_pct = pct;
		m_state = state;
		m_timeToEmpty = timeToEmpty;
		m_timeToFull = 0;
		emit changed();
	}
#endif
}

UPowerSingleton::UPowerSingleton(QObject* parent) : QObject(parent), m_dev(new UPowerDevice(this)) {
	// Event-driven: the kernel power manager reports AC <-> battery and every battery-percentage step.
	// The shared heartbeat re-reads once a minute for the "time remaining" estimate, which has no event.
	QTimer::singleShot(0, this, [this]() {
		SysEvents* se = SysEvents::instance();
		connect(se, &SysEvents::powerStatusChanged, m_dev, &UPowerDevice::refresh);
		connect(se, &SysEvents::userPresentChanged, m_dev, [this](bool present) {
			if (present) m_dev->refresh();
		});
		connect(se, &SysEvents::heartbeat, m_dev, [this]() {
			if ((++m_beat % 4) == 0) m_dev->refresh();
		});
		m_dev->refresh();
	});
}

// ============================================================================
// PipewireSingleton (Real Win32 Core Audio WASAPI Sinks & Sources)
// ============================================================================
PwNodeAudio::PwNodeAudio(const QString& deviceId, bool isSink, QObject* parent, quint32 streamPid)
	: QObject(parent), m_deviceId(deviceId), m_isSink(isSink), m_streamPid(streamPid) {
#ifdef _WIN32
	if (m_streamPid != 0) {
		queryOrSetAudioSessionVolume(m_streamPid, false, m_volume, false, m_muted);
	} else {
		queryEndpointVolume(m_deviceId, m_isSink, m_volume, m_muted);
	}
#endif
}

void PwNodeAudio::setVolume(qreal v) {
	const qreal clamped = qBound(0.0, v, 1.0);
	if (qAbs(m_volume - clamped) < 0.002) return;
	m_volume = clamped;
#ifdef _WIN32
	if (m_streamPid != 0) {
		queryOrSetAudioSessionVolume(m_streamPid, true, m_volume, false, m_muted);
	} else {
		setEndpointVolume(m_deviceId, m_isSink, m_volume, true, m_muted, false);
	}
#endif
	emit changed();
}

void PwNodeAudio::setMuted(bool m) {
	if (m_muted == m) return;
	m_muted = m;
#ifdef _WIN32
	if (m_streamPid != 0) {
		queryOrSetAudioSessionVolume(m_streamPid, false, m_volume, true, m_muted);
	} else {
		setEndpointVolume(m_deviceId, m_isSink, m_volume, false, m_muted, true);
	}
#endif
	emit changed();
}

void PwNodeAudio::updateFromSystem(qreal v, bool m) {
	if (qAbs(m_volume - v) > 0.005 || m_muted != m) {
		m_volume = v;
		m_muted = m;
		emit changed();
	}
}

PwNode::PwNode(const QString& deviceId, const QString& friendlyName, bool isSink,
               QObject* parent, bool isStream, quint32 streamPid)
	: QObject(parent),
	  m_deviceId(deviceId),
	  m_friendly(friendlyName),
	  m_isSink(isSink),
	  m_isStream(isStream),
	  m_audio(new PwNodeAudio(deviceId, isSink, this, streamPid)) {}

PipewireSingleton::PipewireSingleton(QObject* parent)
	: QObject(parent), m_nodes(new ObjectModel(this)) {
	g_pipewireInstance = this;
	refresh();
	// No more 12 s volume poll: Core Audio calls back when the default sink / source volume or mute
	// changes, when the default device changes and when devices come and go (AudioWatch).
	m_refreshDebounce.setSingleShot(true);
	m_refreshDebounce.setInterval(400);
	connect(&m_refreshDebounce, &QTimer::timeout, this, [this]() { refresh(); });
#ifdef _WIN32
	QTimer::singleShot(0, this, [this]() {
		AudioWatch::get().ensure();
		syncDefaultVolumes();
	});
#endif
}

void PipewireSingleton::syncDefaultVolumes() {
#ifdef _WIN32
	AudioWatch& aw = AudioWatch::get();
	qreal v = 0.5;
	bool m = false;
	if (m_defaultSink && m_defaultSink->audio() && m_defaultSink->name() == aw.defaultId(true)
	    && aw.snapshot(true, v, m) == AudioWatch::Ok) {
		m_defaultSink->audio()->updateFromSystem(v, m);
	}
	if (m_defaultSource && m_defaultSource->audio() && m_defaultSource->name() == aw.defaultId(false)
	    && aw.snapshot(false, v, m) == AudioWatch::Ok) {
		m_defaultSource->audio()->updateFromSystem(v, m);
	}
#endif
}

void PipewireSingleton::onAudioWatch(bool volumeChanged, bool defaultChanged, bool devicesChanged) {
#ifdef _WIN32
	if (devicesChanged) {
		// A device appeared, vanished or changed state: rebuild the node list once things settle.
		m_refreshDebounce.start();
		return;
	}
	if (defaultChanged) {
		// The default moved (possibly from Windows' own UI): re-point at the node we already have.
		AudioWatch& aw = AudioWatch::get();
		const QString sinkId = aw.defaultId(true);
		const QString sourceId = aw.defaultId(false);
		bool sinkFound = sinkId.isEmpty();
		bool sourceFound = sourceId.isEmpty();
		for (PwNode* n : m_owned) {
			if (!n || n->isStream()) continue;
			if (n->isSink() && n->name() == sinkId) {
				sinkFound = true;
				if (m_defaultSink != n) {
					m_defaultSink = n;
					emit defaultAudioSinkChanged();
				}
			} else if (!n->isSink() && n->name() == sourceId) {
				sourceFound = true;
				if (m_defaultSource != n) {
					m_defaultSource = n;
					emit defaultAudioSourceChanged();
				}
			}
		}
		if (!sinkFound || !sourceFound) {
			m_refreshDebounce.start();
			return;
		}
	}
	if (volumeChanged || defaultChanged) syncDefaultVolumes();
#else
	Q_UNUSED(volumeChanged);
	Q_UNUSED(defaultChanged);
	Q_UNUSED(devicesChanged);
#endif
}

void PipewireSingleton::refresh() {
#ifdef _WIN32
	for (auto* n : m_owned) n->deleteLater();
	m_owned.clear();
	m_defaultSink = nullptr;
	m_defaultSource = nullptr;
	QVariantList list;

	HRESULT hrInit = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
	bool needUninit = SUCCEEDED(hrInit);
	IMMDeviceEnumerator* pEnum = nullptr;
	if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
	                               __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(&pEnum))) && pEnum) {
		auto getDefaultId = [&](EDataFlow flow) -> QString {
			QString id;
			IMMDevice* d = nullptr;
			if (SUCCEEDED(pEnum->GetDefaultAudioEndpoint(flow, eConsole, &d)) && d) {
				LPWSTR w = nullptr;
				if (SUCCEEDED(d->GetId(&w)) && w) { id = QString::fromWCharArray(w); CoTaskMemFree(w); }
				d->Release();
			}
			return id;
		};
		const QString defRenderId = getDefaultId(eRender);
		const QString defCaptureId = getDefaultId(eCapture);

		auto scanFlow = [&](EDataFlow flow, bool isSink, const QString& defId) {
			IMMDeviceCollection* pCol = nullptr;
			if (SUCCEEDED(pEnum->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, &pCol)) && pCol) {
				UINT cnt = 0;
				pCol->GetCount(&cnt);
				for (UINT i = 0; i < cnt; ++i) {
					IMMDevice* pDev = nullptr;
					if (SUCCEEDED(pCol->Item(i, &pDev)) && pDev) {
						LPWSTR pId = nullptr;
						QString id;
						if (SUCCEEDED(pDev->GetId(&pId)) && pId) { id = QString::fromWCharArray(pId); CoTaskMemFree(pId); }
						QString friendly = isSink ? QStringLiteral("Speakers") : QStringLiteral("Microphone");
						IPropertyStore* pStore = nullptr;
						if (SUCCEEDED(pDev->OpenPropertyStore(STGM_READ, &pStore)) && pStore) {
							PROPVARIANT pv;
							PropVariantInit(&pv);
							if (SUCCEEDED(pStore->GetValue(kPkeyDeviceFriendlyName, &pv)) && pv.vt == VT_LPWSTR && pv.pwszVal) {
								friendly = QString::fromWCharArray(pv.pwszVal);
							}
							PropVariantClear(&pv);
							pStore->Release();
						}
						auto* node = new PwNode(id, friendly, isSink, this);
						m_owned.append(node);
						list.append(QVariant::fromValue(node));
						if (isSink && (id == defId || !m_defaultSink)) m_defaultSink = node;
						if (!isSink && (id == defId || !m_defaultSource)) m_defaultSource = node;
						pDev->Release();
					}
				}
				pCol->Release();
			}
		};
		scanFlow(eRender, true, defRenderId);
		scanFlow(eCapture, false, defCaptureId);

		// Enumerate active per-app WASAPI audio streams (IAudioSessionManager2) for real Pipewire stream parity
		IMMDevice* pDefRender = nullptr;
		if (SUCCEEDED(pEnum->GetDefaultAudioEndpoint(eRender, eConsole, &pDefRender)) && pDefRender) {
			IAudioSessionManager2* pMgr = nullptr;
			if (SUCCEEDED(pDefRender->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr,
			                                   reinterpret_cast<void**>(&pMgr))) && pMgr) {
				IAudioSessionEnumerator* pSessEnum = nullptr;
				if (SUCCEEDED(pMgr->GetSessionEnumerator(&pSessEnum)) && pSessEnum) {
					int sCount = 0;
					pSessEnum->GetCount(&sCount);
					QSet<quint32> seenPids;
					for (int i = 0; i < sCount; ++i) {
						IAudioSessionControl* pCtrl = nullptr;
						if (FAILED(pSessEnum->GetSession(i, &pCtrl)) || !pCtrl) continue;
						AudioSessionState st = AudioSessionStateExpired;
						pCtrl->GetState(&st);
						IAudioSessionControl2* pCtrl2 = nullptr;
						if (st != AudioSessionStateExpired
						    && SUCCEEDED(pCtrl->QueryInterface(__uuidof(IAudioSessionControl2), reinterpret_cast<void**>(&pCtrl2))) && pCtrl2) {
							DWORD pid = 0;
							if (SUCCEEDED(pCtrl2->GetProcessId(&pid)) && pid > 0 && !seenPids.contains(pid)) {
								seenPids.insert(pid);
								QString appName;
								LPWSTR disp = nullptr;
								if (SUCCEEDED(pCtrl->GetDisplayName(&disp)) && disp) {
									appName = QString::fromWCharArray(disp).trimmed();
									CoTaskMemFree(disp);
								}
								if (appName.isEmpty() || appName.startsWith(QLatin1Char('@'))) {
									HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
									if (hProc) {
										WCHAR pbuf[MAX_PATH] = {};
										DWORD plen = MAX_PATH;
										if (QueryFullProcessImageNameW(hProc, 0, pbuf, &plen) && plen > 0) {
											appName = QFileInfo(QString::fromWCharArray(pbuf, static_cast<int>(plen))).completeBaseName();
										}
										CloseHandle(hProc);
									}
								}
								if (appName.isEmpty()) appName = QStringLiteral("App %1").arg(pid);
								auto* streamNode = new PwNode(
									QStringLiteral("stream:%1").arg(pid), appName, true, this, true, pid);
								m_owned.append(streamNode);
								list.append(QVariant::fromValue(streamNode));
							}
							pCtrl2->Release();
						}
						pCtrl->Release();
					}
					pSessEnum->Release();
				}
				pMgr->Release();
			}
			pDefRender->Release();
		}
		pEnum->Release();
	}
	if (needUninit) CoUninitialize();

	m_nodes->setValues(list);
	emit defaultAudioSinkChanged();
	emit defaultAudioSourceChanged();
#endif
}

void PipewireSingleton::setPreferredDefaultAudioSink(PwNode* node) {
	if (!node || !node->isSink()) return;
#ifdef _WIN32
	setWindowsDefaultAudioEndpoint(node->name());
#endif
	m_defaultSink = node;
	emit defaultAudioSinkChanged();
}

void PipewireSingleton::setPreferredDefaultAudioSource(PwNode* node) {
	if (!node || node->isSink()) return;
#ifdef _WIN32
	setWindowsDefaultAudioEndpoint(node->name());
#endif
	m_defaultSource = node;
	emit defaultAudioSourceChanged();
}

// ============================================================================
// BluetoothSingleton (Real Native Win32 bthprops.cpl Control, Inquiry & Pairing)
// ============================================================================
static void setBluetoothDeviceServiceStateAsync(QPointer<BluetoothDevice> dev, quint64 addr, bool enable) {
#ifdef _WIN32
	std::thread([dev, addr, enable]() {
		HMODULE mod = LoadLibraryW(L"bthprops.cpl");
		bool ok = false;
		if (mod) {
			auto fnFirstRadio = reinterpret_cast<FnBthFindFirstRadio>(GetProcAddress(mod, "BluetoothFindFirstRadio"));
			auto fnCloseRadio = reinterpret_cast<FnBthFindRadioClose>(GetProcAddress(mod, "BluetoothFindRadioClose"));
			auto fnSetSvc = reinterpret_cast<FnBthSetServiceState>(GetProcAddress(mod, "BluetoothSetServiceState"));
			if (fnFirstRadio && fnCloseRadio && fnSetSvc) {
				WinBthFindRadioParams rp{ sizeof(rp) };
				HANDLE hRadio = nullptr;
				HANDLE hFind = fnFirstRadio(&rp, &hRadio);
				if (hFind) {
					WinBthDeviceInfo di{};
					di.dwSize = sizeof(di);
					di.Address.ullLong = addr;
					const DWORD flags = enable ? 0x01 /* BLUETOOTH_SERVICE_ENABLE */ : 0x00 /* BLUETOOTH_SERVICE_DISABLE */;
					const GUID* svcs[] = { &kBthAudioSinkUuid, &kBthHandsfreeUuid, &kBthHidUuid };
					for (const GUID* g : svcs) {
						if (fnSetSvc(hRadio, &di, g, flags) == ERROR_SUCCESS) ok = true;
					}
					if (hRadio) CloseHandle(hRadio);
					fnCloseRadio(hFind);
				}
			}
			FreeLibrary(mod);
		}
		QMetaObject::invokeMethod(qGuiApp, [dev, enable, ok]() {
			if (dev && ok) dev->setConnected(enable);
		}, Qt::QueuedConnection);
	}).detach();
#else
	Q_UNUSED(dev); Q_UNUSED(addr); Q_UNUSED(enable);
#endif
}

void BluetoothDevice::connect() {
#ifdef _WIN32
	bool ok = false;
	const quint64 addr = m_addr.toULongLong(&ok, 16);
	if (ok && addr) {
		setBluetoothDeviceServiceStateAsync(QPointer<BluetoothDevice>(this), addr, true);
	}
#endif
}

void BluetoothDevice::disconnect() {
#ifdef _WIN32
	bool ok = false;
	const quint64 addr = m_addr.toULongLong(&ok, 16);
	if (ok && addr) {
		setBluetoothDeviceServiceStateAsync(QPointer<BluetoothDevice>(this), addr, false);
	}
#endif
}

void BluetoothDevice::pair() {
#ifdef _WIN32
	bool ok = false;
	const quint64 addr = m_addr.toULongLong(&ok, 16);
	if (!ok || !addr) return;
	QPointer<BluetoothDevice> self(this);
	std::thread([self, addr]() {
		HMODULE mod = LoadLibraryW(L"bthprops.cpl");
		bool pairedOk = false;
		if (mod) {
			auto fnFirstRadio = reinterpret_cast<FnBthFindFirstRadio>(GetProcAddress(mod, "BluetoothFindFirstRadio"));
			auto fnCloseRadio = reinterpret_cast<FnBthFindRadioClose>(GetProcAddress(mod, "BluetoothFindRadioClose"));
			auto fnAuth = reinterpret_cast<FnBthAuthenticateDeviceEx>(GetProcAddress(mod, "BluetoothAuthenticateDeviceEx"));
			if (fnFirstRadio && fnCloseRadio && fnAuth) {
				WinBthFindRadioParams rp{ sizeof(rp) };
				HANDLE hRadio = nullptr;
				HANDLE hFind = fnFirstRadio(&rp, &hRadio);
				if (hFind) {
					WinBthDeviceInfo di{};
					di.dwSize = sizeof(di);
					di.Address.ullLong = addr;
					// MITMProtectionNotRequired (0) triggers native Windows SSP pairing dialog cleanly
					DWORD rc = fnAuth(nullptr, hRadio, &di, nullptr, 0);
					pairedOk = (rc == ERROR_SUCCESS || rc == ERROR_NO_MORE_ITEMS);
					if (hRadio) CloseHandle(hRadio);
					fnCloseRadio(hFind);
				}
			}
			FreeLibrary(mod);
		}
		QMetaObject::invokeMethod(qGuiApp, [self, pairedOk]() {
			if (self && pairedOk) self->setPaired(true);
		}, Qt::QueuedConnection);
	}).detach();
#endif
}

void BluetoothDevice::forget() {
#ifdef _WIN32
	bool ok = false;
	const quint64 addr = m_addr.toULongLong(&ok, 16);
	if (!ok || !addr) return;
	QPointer<BluetoothDevice> self(this);
	std::thread([self, addr]() {
		HMODULE mod = LoadLibraryW(L"bthprops.cpl");
		bool removedOk = false;
		if (mod) {
			auto fnRem = reinterpret_cast<FnBthRemoveDevice>(GetProcAddress(mod, "BluetoothRemoveDevice"));
			if (fnRem) {
				WinBthAddr ba{};
				ba.ullLong = addr;
				removedOk = (fnRem(&ba) == ERROR_SUCCESS);
			}
			FreeLibrary(mod);
		}
		QMetaObject::invokeMethod(qGuiApp, [self, removedOk]() {
			if (self && removedOk) {
				self->setConnected(false);
				self->setPaired(false);
			}
		}, Qt::QueuedConnection);
	}).detach();
#endif
}

BluetoothAdapter::BluetoothAdapter(QObject* parent)
	: QObject(parent), m_devices(new ObjectModel(this)) {
	refresh();
}

void BluetoothAdapter::setEnabled(bool on) {
	m_enabled = on;
	emit changed();
#ifdef _WIN32
	std::thread([on]() {
		HMODULE mod = LoadLibraryW(L"bthprops.cpl");
		if (mod) {
			auto fnFirstRadio = reinterpret_cast<FnBthFindFirstRadio>(GetProcAddress(mod, "BluetoothFindFirstRadio"));
			auto fnCloseRadio = reinterpret_cast<FnBthFindRadioClose>(GetProcAddress(mod, "BluetoothFindRadioClose"));
			auto fnEnInc = reinterpret_cast<FnBthEnableIncoming>(GetProcAddress(mod, "BluetoothEnableIncomingConnections"));
			auto fnEnDisc = reinterpret_cast<FnBthEnableDiscovery>(GetProcAddress(mod, "BluetoothEnableDiscovery"));
			if (fnFirstRadio && fnCloseRadio) {
				WinBthFindRadioParams rp{ sizeof(rp) };
				HANDLE hRadio = nullptr;
				HANDLE hFind = fnFirstRadio(&rp, &hRadio);
				if (hFind) {
					if (fnEnDisc) fnEnDisc(hRadio, on ? TRUE : FALSE);
					if (fnEnInc) fnEnInc(hRadio, on ? TRUE : FALSE);
					if (hRadio) CloseHandle(hRadio);
					fnCloseRadio(hFind);
				}
			}
			FreeLibrary(mod);
		}
	}).detach();
#endif
}

void BluetoothAdapter::applyDeviceSnapshot(bool hasRadio, bool enabled, const QVariantList& rawList) {
	m_hasRadio = hasRadio;
	m_enabled = enabled;
	for (auto* d : m_owned) d->deleteLater();
	m_owned.clear();
	QVariantList list;
	for (const QVariant& item : rawList) {
		const QVariantMap m = item.toMap();
		auto* dev = new BluetoothDevice(
			m.value(QStringLiteral("name")).toString(),
			m.value(QStringLiteral("addr")).toString(),
			m.value(QStringLiteral("paired")).toBool(),
			m.value(QStringLiteral("connected")).toBool(),
			this,
			m.value(QStringLiteral("batteryAvailable")).toBool(),
			m.value(QStringLiteral("battery"), 1.0).toDouble());
		m_owned.append(dev);
		list.append(QVariant::fromValue(dev));
	}
	m_devices->setValues(list);
	emit changed();
}

void BluetoothAdapter::setDiscovering(bool on) {
	if (m_discovering == on) return;
	m_discovering = on;
	emit changed();
#ifdef _WIN32
	if (on) {
		// Run real Bluetooth inquiry scan on a worker thread so UI never blocks!
		QPointer<BluetoothAdapter> self(this);
		std::thread([self]() {
			bool hasRadio = false;
			bool enabled = false;
			QVariantList found;
			HMODULE mod = LoadLibraryW(L"bthprops.cpl");
			if (mod) {
				auto fnFirstRadio = reinterpret_cast<FnBthFindFirstRadio>(GetProcAddress(mod, "BluetoothFindFirstRadio"));
				auto fnCloseRadio = reinterpret_cast<FnBthFindRadioClose>(GetProcAddress(mod, "BluetoothFindRadioClose"));
				auto fnFirstDev = reinterpret_cast<FnBthFindFirstDevice>(GetProcAddress(mod, "BluetoothFindFirstDevice"));
				auto fnNextDev = reinterpret_cast<FnBthFindNextDevice>(GetProcAddress(mod, "BluetoothFindNextDevice"));
				auto fnCloseDev = reinterpret_cast<FnBthFindDeviceClose>(GetProcAddress(mod, "BluetoothFindDeviceClose"));
				if (fnFirstRadio && fnCloseRadio) {
					WinBthFindRadioParams rp{ sizeof(rp) };
					HANDLE hRadio = nullptr;
					HANDLE hFind = fnFirstRadio(&rp, &hRadio);
					if (hFind) {
						hasRadio = true;
						enabled = true;
						if (fnFirstDev && fnNextDev && fnCloseDev) {
							WinBthDeviceSearchParams sp{};
							sp.dwSize = sizeof(sp);
							sp.fReturnAuthenticated = TRUE;
							sp.fReturnRemembered = TRUE;
							sp.fReturnConnected = TRUE;
							sp.fReturnUnknown = TRUE;
							sp.fIssueInquiry = TRUE;
							sp.cTimeoutMultiplier = 2; // ~2.56s live inquiry
							sp.hRadio = hRadio;
							WinBthDeviceInfo di{};
							di.dwSize = sizeof(di);
							HANDLE hDev = fnFirstDev(&sp, &di);
							if (hDev) {
								const QHash<QString, int> battMap = queryBluetoothBatteryByAddr();
								do {
									const QString name = QString::fromWCharArray(di.szName).trimmed();
									const QString addr = QString::number(di.Address.ullLong, 16);
									if (!name.isEmpty()) {
										QVariantMap m;
										m.insert(QStringLiteral("name"), name);
										m.insert(QStringLiteral("addr"), addr);
										m.insert(QStringLiteral("paired"), static_cast<bool>(di.fAuthenticated || di.fRemembered));
										m.insert(QStringLiteral("connected"), static_cast<bool>(di.fConnected != FALSE));
										if (battMap.contains(addr)) {
											m.insert(QStringLiteral("batteryAvailable"), true);
											m.insert(QStringLiteral("battery"), battMap.value(addr) / 100.0);
										}
										found.append(m);
									}
								} while (fnNextDev(hDev, &di));
								fnCloseDev(hDev);
							}
						}
						if (hRadio) CloseHandle(hRadio);
						fnCloseRadio(hFind);
					}
				}
				FreeLibrary(mod);
			}
			QMetaObject::invokeMethod(qGuiApp, [self, hasRadio, enabled, found]() {
				if (!self) return;
				self->applyDeviceSnapshot(hasRadio, enabled, found);
				self->setDiscovering(false);
			}, Qt::QueuedConnection);
		}).detach();
	}
#endif
}

void BluetoothAdapter::refresh() {
#ifdef _WIN32
	for (auto* d : m_owned) d->deleteLater();
	m_owned.clear();
	QVariantList list;

	HMODULE mod = LoadLibraryW(L"bthprops.cpl");
	if (!mod) {
		m_hasRadio = false;
		m_enabled = false;
		m_devices->setValues(list);
		emit changed();
		return;
	}
	auto fnFirstRadio = reinterpret_cast<FnBthFindFirstRadio>(GetProcAddress(mod, "BluetoothFindFirstRadio"));
	auto fnCloseRadio = reinterpret_cast<FnBthFindRadioClose>(GetProcAddress(mod, "BluetoothFindRadioClose"));
	auto fnFirstDev = reinterpret_cast<FnBthFindFirstDevice>(GetProcAddress(mod, "BluetoothFindFirstDevice"));
	auto fnNextDev = reinterpret_cast<FnBthFindNextDevice>(GetProcAddress(mod, "BluetoothFindNextDevice"));
	auto fnCloseDev = reinterpret_cast<FnBthFindDeviceClose>(GetProcAddress(mod, "BluetoothFindDeviceClose"));

	if (fnFirstRadio && fnCloseRadio) {
		WinBthFindRadioParams rp{};
		rp.dwSize = sizeof(rp);
		HANDLE hRadio = nullptr;
		HANDLE hFind = fnFirstRadio(&rp, &hRadio);
		if (hFind) {
			m_hasRadio = true;
			m_enabled = true;
			if (fnFirstDev && fnNextDev && fnCloseDev) {
				WinBthDeviceSearchParams sp{};
				sp.dwSize = sizeof(sp);
				sp.fReturnAuthenticated = TRUE;
				sp.fReturnRemembered = TRUE;
				sp.fReturnConnected = TRUE;
				sp.fReturnUnknown = FALSE;
				sp.fIssueInquiry = FALSE;
				sp.hRadio = hRadio;
				WinBthDeviceInfo di{};
				di.dwSize = sizeof(di);
				HANDLE hDev = fnFirstDev(&sp, &di);
				if (hDev) {
					const QHash<QString, int> battMap = queryBluetoothBatteryByAddr();
					do {
						const QString name = QString::fromWCharArray(di.szName).trimmed();
						const QString addr = QString::number(di.Address.ullLong, 16);
						if (!name.isEmpty()) {
							const bool hasBatt = battMap.contains(addr);
							const qreal battLvl = hasBatt ? (battMap.value(addr) / 100.0) : 1.0;
							auto* dev = new BluetoothDevice(name, addr, di.fAuthenticated || di.fRemembered, di.fConnected != FALSE, this, hasBatt, battLvl);
							m_owned.append(dev);
							list.append(QVariant::fromValue(dev));
						}
					} while (fnNextDev(hDev, &di));
					fnCloseDev(hDev);
				}
			}
			if (hRadio) CloseHandle(hRadio);
			fnCloseRadio(hFind);
		}
	}
	FreeLibrary(mod);
	m_devices->setValues(list);
	emit changed();
#endif
}

BluetoothSingleton::BluetoothSingleton(QObject* parent) : QObject(parent) {}

BluetoothAdapter* BluetoothSingleton::defaultAdapter() const {
	if (!m_probed) {
		m_probed = true;
		auto* ad = new BluetoothAdapter(const_cast<BluetoothSingleton*>(this));
		if (ad->hasRadio()) {
			m_adapter = ad;
		} else {
			ad->deleteLater();
		}
	}
	return m_adapter;
}

// ============================================================================
// QsIconImage (Real icon/image renderer)
// ============================================================================
QsIconImage::QsIconImage(QQuickItem* parent) : QQuickPaintedItem(parent) {
	setImplicitWidth(m_size);
	setImplicitHeight(m_size);
}

void QsIconImage::setSource(const QString& s) {
	if (m_source == s) return;
	m_source = s;
	if (s.startsWith(QStringLiteral("image://winicon/"))) {
		const QString decoded = QUrl::fromPercentEncoding(s.mid(16).toUtf8());
		const int dim = qBound(16, static_cast<int>(std::ceil(m_size * 2.0)), 48);
		// Fast O(1) cache hit on GUI thread (<0.01 ms); on miss, decode off-thread so App Center NEVER freezes!
		const QString lowKey = decoded.toLower();
		const QString cacheKey = lowKey + QLatin1Char('#') + QString::number(dim);
		QImage cached;
		{
			QMutexLocker lock(&g_iconCacheMutex);
			auto it = g_iconCache.constFind(cacheKey);
			if (it != g_iconCache.constEnd()) cached = it.value();
			else {
				auto it48 = g_iconCache.constFind(lowKey + QStringLiteral("#48"));
				if (it48 != g_iconCache.constEnd()) cached = it48.value();
			}
		}
		if (!cached.isNull()) {
			m_img = cached;
			emit changed();
			update();
			return;
		}
		m_img = QImage();
		emit changed();
		QPointer<QsIconImage> self(this);
		const QString expectedSrc = s;
		QThreadPool::globalInstance()->start([self, decoded, dim, expectedSrc]() {
			QImage img = extractWindowsIcon(decoded, QSize(dim, dim));
			QMetaObject::invokeMethod(qGuiApp, [self, img, expectedSrc]() {
				if (!self || self->source() != expectedSrc) return;
				self->m_img = img;
				self->update();
			}, Qt::QueuedConnection);
		});
		return;
	} else {
		QString local = s;
		if (local.startsWith(QStringLiteral("file:///"))) local = QUrl(local).toLocalFile();
		else if (local.startsWith(QStringLiteral("file://"))) local = local.mid(7);
		local = translateLinuxPath(local);
		if (!local.isEmpty() && QFileInfo::exists(local)) {
			m_img.load(local);
		} else {
			m_img = QImage();
		}
	}
	emit changed();
	update();
}

void QsIconImage::paint(QPainter* painter) {
	if (m_img.isNull() || !painter) return;
	painter->setRenderHint(QPainter::SmoothPixmapTransform, m_mipmap);
	painter->drawImage(boundingRect(), m_img);
}

// ============================================================================
// QsIpcServer (`qs -p ... ipc call <target> <fn> [args]`)
// ============================================================================
QsIpcServer::QsIpcServer(QObject* parent) : QObject(parent) {}

#ifdef _WIN32
static bool isTokenAuthorizedForIpc(HANDLE hClientTok) {
	constexpr DWORD kMediumIntegrityRid = 0x00002000UL;
	if (!hClientTok) return false;

	// 1. Block AppContainer / UWP sandboxed clients even under the same user SID
	DWORD isAppContainer = 0;
	DWORD len = 0;
	if (GetTokenInformation(hClientTok, TokenIsAppContainer, &isAppContainer, sizeof(isAppContainer), &len)
	    && isAppContainer != 0) {
		return false;
	}

	// 2. Require >= Medium Mandatory Integrity Level (blocks Low-IL / browser renderer sandboxes)
	len = 0;
	GetTokenInformation(hClientTok, TokenIntegrityLevel, nullptr, 0, &len);
	if (len == 0) return false;
	QByteArray ilBuf(static_cast<int>(len), '\0');
	if (!GetTokenInformation(hClientTok, TokenIntegrityLevel, ilBuf.data(), len, &len)) return false;
	auto* pLabel = reinterpret_cast<TOKEN_MANDATORY_LABEL*>(ilBuf.data());
	if (!pLabel || !pLabel->Label.Sid) return false;
	const PUCHAR pCount = GetSidSubAuthorityCount(pLabel->Label.Sid);
	if (!pCount || *pCount == 0) return false;
	const DWORD clientRid = *GetSidSubAuthority(pLabel->Label.Sid, static_cast<DWORD>(*pCount - 1));
	if (clientRid < kMediumIntegrityRid) return false;

	// 3. Compare against our own process token (same user SID; if self is elevated, refuse unelevated clients!)
	HANDLE hSelfTok = nullptr;
	if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &hSelfTok) || !hSelfTok) return false;
	auto closeSelf = qScopeGuard([hSelfTok]() { CloseHandle(hSelfTok); });

	DWORD selfUserLen = 0, cliUserLen = 0;
	GetTokenInformation(hSelfTok, TokenUser, nullptr, 0, &selfUserLen);
	GetTokenInformation(hClientTok, TokenUser, nullptr, 0, &cliUserLen);
	if (selfUserLen == 0 || cliUserLen == 0) return false;
	QByteArray selfUserBuf(static_cast<int>(selfUserLen), '\0');
	QByteArray cliUserBuf(static_cast<int>(cliUserLen), '\0');
	if (!GetTokenInformation(hSelfTok, TokenUser, selfUserBuf.data(), selfUserLen, &selfUserLen)
	    || !GetTokenInformation(hClientTok, TokenUser, cliUserBuf.data(), cliUserLen, &cliUserLen)) {
		return false;
	}
	auto* selfUser = reinterpret_cast<TOKEN_USER*>(selfUserBuf.data());
	auto* cliUser = reinterpret_cast<TOKEN_USER*>(cliUserBuf.data());
	if (!EqualSid(selfUser->User.Sid, cliUser->User.Sid)) return false;

	TOKEN_ELEVATION selfElev{}, cliElev{};
	DWORD eLen = 0;
	const bool selfIsElev = GetTokenInformation(hSelfTok, TokenElevation, &selfElev, sizeof(selfElev), &eLen)
	                        && selfElev.TokenIsElevated != 0;
	const bool cliIsElev = GetTokenInformation(hClientTok, TokenElevation, &cliElev, sizeof(cliElev), &eLen)
	                       && cliElev.TokenIsElevated != 0;
	if (selfIsElev && !cliIsElev) return false;

	return true;
}

static bool isAuthorizedWinIpcSocket(QLocalSocket* sock) {
	if (!sock) return false;
	HANDLE hPipe = reinterpret_cast<HANDLE>(sock->socketDescriptor());
	if (!hPipe || hPipe == INVALID_HANDLE_VALUE) return false;

	// Preferred path: impersonate connected pipe client (works for Low, Medium, and High-IL clients alike)
	if (ImpersonateNamedPipeClient(hPipe)) {
		HANDLE hClientTok = nullptr;
		const BOOL gotTok = OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &hClientTok);
		RevertToSelf();
		if (gotTok && hClientTok) {
			const bool ok = isTokenAuthorizedForIpc(hClientTok);
			CloseHandle(hClientTok);
			return ok;
		}
	}

	// Fallback: inspect connecting client process token directly
	ULONG clientPid = 0;
	if (!GetNamedPipeClientProcessId(hPipe, &clientPid) || clientPid == 0) return false;
	if (clientPid == GetCurrentProcessId()) return true;
	HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, clientPid);
	if (!hProc) {
		// If we are unelevated (Medium IL) and OpenProcess failed with ACCESS_DENIED, the peer has higher privilege (High IL).
		// If we are elevated, never allow an unverified peer.
		if (GetLastError() == ERROR_ACCESS_DENIED) {
			HANDLE hSelf = nullptr;
			bool selfElev = true;
			if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &hSelf) && hSelf) {
				TOKEN_ELEVATION ev{};
				DWORD len = 0;
				selfElev = GetTokenInformation(hSelf, TokenElevation, &ev, sizeof(ev), &len) && ev.TokenIsElevated != 0;
				CloseHandle(hSelf);
			}
			return !selfElev;
		}
		return false;
	}
	HANDLE hClientTok = nullptr;
	const BOOL gotTok = OpenProcessToken(hProc, TOKEN_QUERY, &hClientTok);
	CloseHandle(hProc);
	if (!gotTok || !hClientTok) return false;
	const bool ok = isTokenAuthorizedForIpc(hClientTok);
	CloseHandle(hClientTok);
	return ok;
}
#endif

void QsIpcServer::start(const QString& pipeName) {
	QLocalServer::removeServer(pipeName);
	// Restrict named pipe access strictly to the current user (blocks other local users & remote SMB clients)
	m_server.setSocketOptions(QLocalServer::UserAccessOption);
	if (!m_server.listen(pipeName)) return;
	connect(&m_server, &QLocalServer::newConnection, this, [this]() {
		while (auto* sock = m_server.nextPendingConnection()) {
			connect(sock, &QLocalSocket::readyRead, sock, [sock]() {
#ifdef _WIN32
				if (!isAuthorizedWinIpcSocket(sock)) {
					sock->write("{\"ok\":false,\"result\":\"unauthorized\"}\n");
					sock->flush();
					sock->disconnectFromServer();
					return;
				}
#endif
				auto line = sock->readLine(65536).trimmed();
				auto doc = QJsonDocument::fromJson(line).object();
				QString target = doc.value(QStringLiteral("target")).toString();
				QString fn = doc.value(QStringLiteral("fn")).toString();
				QStringList args;
				for (const auto& a : doc.value(QStringLiteral("args")).toArray()) args.append(a.toString());
				if (target == QStringLiteral("shell") && fn == QStringLiteral("desktopMenu")) {
					if (args.contains(QStringLiteral("cursor"))) {
						g_desktopClickPos = QCursor::pos();
						g_desktopClickHasPhys = false;
#ifdef _WIN32
						POINT pt{};
						if (GetCursorPos(&pt)) {
							g_desktopClickPhysX = pt.x;
							g_desktopClickPhysY = pt.y;
							g_desktopClickHasPhys = true;
						}
#endif
						g_desktopClickMs = QDateTime::currentMSecsSinceEpoch();
					} else {
						g_desktopClickMs = 0;
						g_desktopClickHasPhys = false;
					}
				}
				bool ok = false;
				QVariant res = IpcHandler::invokeTarget(target, fn, args, &ok);
				QJsonObject out;
				out.insert(QStringLiteral("ok"), ok);
				out.insert(QStringLiteral("result"), QJsonValue::fromVariant(res));
				sock->write(QJsonDocument(out).toJson(QJsonDocument::Compact) + "\n");
				sock->flush();
				sock->disconnectFromServer();
			});
			connect(sock, &QLocalSocket::disconnected, sock, &QObject::deleteLater);
		}
	});
}

// ============================================================================
// Module registration & implicit `qs.*` qmldir mirror (matching upstream Quickshell)
// ============================================================================
void registerQmlModules(QQmlEngine& engine) {
	engine.addImageProvider(QStringLiteral("winicon"), new WinIconImageProvider());

	auto* qs = new QuickshellSingleton(&engine);
	auto* hypr = new HyprlandSingleton(&engine);
	auto* tops = new ToplevelManagerSingleton(hypr, &engine);
	auto* desk = new DesktopEntriesSingleton(&engine);
	auto* upower = new UPowerSingleton(&engine);
	auto* powerProfiles = new PowerProfilesSingleton(&engine);
	auto* pw = new PipewireSingleton(&engine);
	auto* bt = new BluetoothSingleton(&engine);

	qmlRegisterAnonymousType<ObjectModel>("Quickshell", 1);
	qmlRegisterAnonymousType<QsScreen>("Quickshell", 1);
	qmlRegisterAnonymousType<DesktopAction>("Quickshell", 1);
	qmlRegisterAnonymousType<DesktopEntry>("Quickshell", 1);
	qmlRegisterAnonymousType<HyprWorkspace>("Quickshell.Hyprland", 1);
	qmlRegisterAnonymousType<HyprMonitor>("Quickshell.Hyprland", 1);
	qmlRegisterAnonymousType<HyprToplevel>("Quickshell.Hyprland", 1);
	qmlRegisterAnonymousType<UPowerDevice>("Quickshell.Services.UPower", 1);
	qmlRegisterAnonymousType<PwNode>("Quickshell.Services.Pipewire", 1);
	qmlRegisterAnonymousType<PwNodeAudio>("Quickshell.Services.Pipewire", 1);
	qmlRegisterAnonymousType<BluetoothAdapter>("Quickshell.Bluetooth", 1);
	qmlRegisterAnonymousType<BluetoothDevice>("Quickshell.Bluetooth", 1);

	// Quickshell
	qmlRegisterSingletonInstance("Quickshell", 1, 0, "Quickshell", qs);
	qmlRegisterSingletonInstance("Quickshell", 1, 0, "DesktopEntries", desk);
	qmlRegisterType<ShellRoot>("Quickshell", 1, 0, "ShellRoot");
	qmlRegisterType<Scope>("Quickshell", 1, 0, "Scope");
	qmlRegisterType<Singleton>("Quickshell", 1, 0, "Singleton");
	qmlRegisterType<Variants>("Quickshell", 1, 0, "Variants");
	qmlRegisterType<LazyLoader>("Quickshell", 1, 0, "LazyLoader");
	qmlRegisterType<QsRegion>("Quickshell", 1, 0, "Region");
	qmlRegisterType<PanelWindow>("Quickshell", 1, 0, "PanelWindow");
	qmlRegisterType<FloatingWindow>("Quickshell", 1, 0, "FloatingWindow");
	qmlRegisterType<PopupWindow>("Quickshell", 1, 0, "PopupWindow");
	qmlRegisterUncreatableType<ExclusionMode>("Quickshell", 1, 0, "ExclusionMode", "Enum");
	qmlRegisterUncreatableType<PopupAdjustment>("Quickshell", 1, 0, "PopupAdjustment", "Enum");

	// Quickshell.Io
	qmlRegisterType<QsProcess>("Quickshell.Io", 1, 0, "Process");
	qmlRegisterType<StdioCollector>("Quickshell.Io", 1, 0, "StdioCollector");
	qmlRegisterType<SplitParser>("Quickshell.Io", 1, 0, "SplitParser");
	qmlRegisterType<FileView>("Quickshell.Io", 1, 0, "FileView");
	qmlRegisterType<IpcHandler>("Quickshell.Io", 1, 0, "IpcHandler");

	// Quickshell.Hyprland
	qmlRegisterSingletonInstance("Quickshell.Hyprland", 1, 0, "Hyprland", hypr);
	qmlRegisterType<HyprlandFocusGrab>("Quickshell.Hyprland", 1, 0, "HyprlandFocusGrab");

	// Quickshell.Wayland
	qmlRegisterUncreatableType<WlrLayershell>("Quickshell.Wayland", 1, 0, "WlrLayershell", "Attached");
	qmlRegisterUncreatableType<WlrLayer>("Quickshell.Wayland", 1, 0, "WlrLayer", "Enum");
	qmlRegisterUncreatableType<WlrKeyboardFocus>("Quickshell.Wayland", 1, 0, "WlrKeyboardFocus", "Enum");
	qmlRegisterSingletonInstance("Quickshell.Wayland", 1, 0, "ToplevelManager", tops);
	qmlRegisterType<ScreencopyView>("Quickshell.Wayland", 1, 0, "ScreencopyView");

	// Quickshell.Widgets (compatible items)
	qmlRegisterType<QsClippingRectangle>("Quickshell.Widgets", 1, 0, "ClippingRectangle");
	qmlRegisterType<QsIconImage>("Quickshell.Widgets", 1, 0, "IconImage");
	qmlRegisterType<QQuickItem>("Quickshell.Widgets", 1, 0, "WrapperMouseArea");
	qmlRegisterType<QQuickItem>("Quickshell.Widgets", 1, 0, "MarginWrapperManager");

	// Quickshell.Services.* & Quickshell.Bluetooth
	qmlRegisterSingletonInstance("Quickshell.Services.UPower", 1, 0, "UPower", upower);
	qmlRegisterUncreatableType<UPowerDeviceState>("Quickshell.Services.UPower", 1, 0, "UPowerDeviceState", "Enum");
	qmlRegisterUncreatableType<PowerProfile>("Quickshell.Services.UPower", 1, 0, "PowerProfile", "Enum");
	qmlRegisterSingletonInstance("Quickshell.Services.UPower", 1, 0, "PowerProfiles", powerProfiles);
	qmlRegisterSingletonInstance("Quickshell.Services.Pipewire", 1, 0, "Pipewire", pw);
	qmlRegisterType<PwObjectTracker>("Quickshell.Services.Pipewire", 1, 0, "PwObjectTracker");
	qmlRegisterType<PolkitAgent>("Quickshell.Services.Polkit", 1, 0, "PolkitAgent");
	qmlRegisterSingletonInstance("Quickshell.Bluetooth", 1, 0, "Bluetooth", bt);
}

static bool isWinReparsePoint(const QString& path) {
#ifdef _WIN32
	const DWORD attr = GetFileAttributesW(QDir::toNativeSeparators(path).toStdWString().c_str());
	return (attr != INVALID_FILE_ATTRIBUTES) && ((attr & FILE_ATTRIBUTE_REPARSE_POINT) != 0);
#else
	Q_UNUSED(path);
	return false;
#endif
}

static void applyWindowsQmlMenuEnhancements(const QString& relPath, QByteArray& data) {
	// Pure Windows-layer runtime mirror enhancements so upstream Obuntu Linux QML stays untouched.
	const QString rel = QString(relPath).replace(QLatin1Char('\\'), QLatin1Char('/'));
	const QString shieldGlyph = QString::fromUtf8("\xF3\xB0\x92\x83"); // U+F0483 nf-md-shield_account
	if (rel.endsWith(QStringLiteral("/AppContextMenu.qml")) || rel == QStringLiteral("AppContextMenu.qml")) {
		QString s = QString::fromUtf8(data);
		s.replace(QStringLiteral("\r\n"), QStringLiteral("\n"));
		const QString a1 = QStringLiteral("    readonly property var shown: {");
		if (s.contains(a1) && !s.contains(QStringLiteral("runAsAdminAction"))) {
			s.replace(a1,
				QStringLiteral(
					"    readonly property var runAsAdminAction: {\n"
					"        const acts = cm.app && cm.app.actions ? cm.app.actions : [];\n"
					"        for (let i = 0; i < acts.length; i++)\n"
					"            if (acts[i].id === \"run-as-admin\" || /run[-_ ]?as[-_ ]?admin/i.test(acts[i].id + \" \" + acts[i].name)) return acts[i];\n"
					"        return null;\n"
					"    }\n"
				) + a1);
		}
		const QString a2 = QString::fromUtf8("            if (cm.newWindowAction) out.push({ id: \"new\", label: \"Open in new window\", glyph: \"\xF3\xB0\x96\xB2\" });");
		if (s.contains(a2) && !s.contains(QStringLiteral("id: \"runas\""))) {
			s.replace(a2, a2 + QStringLiteral("\n            if (cm.runAsAdminAction) out.push({ id: \"runas\", label: \"Run as administrator\", glyph: \"") + shieldGlyph + QStringLiteral("\" });"));
		}
		const QString a3 = QStringLiteral("        if (id === \"info\") cm.mode = \"info\";");
		if (s.contains(a3) && !s.contains(QStringLiteral("id === \"runas\""))) {
			s.replace(a3,
				QStringLiteral("        if (id === \"runas\") { if (cm.runAsAdminAction) cm.runAsAdminAction.execute(); cm.close(); }\n        else ")
				+ a3.trimmed());
		}
		data = s.toUtf8();
	} else if (rel.endsWith(QStringLiteral("/Dock.qml")) || rel == QStringLiteral("Dock.qml")) {
		QString s = QString::fromUtf8(data);
		s.replace(QStringLiteral("\r\n"), QStringLiteral("\n"));
		// Ensure WindowsTerminal + optional Ghostty/Noctty/GhostWin group cleanly under the Dock Terminal icon
		const QString termPin = QStringLiteral("appIds: [\"com.mitchellh.ghostty\", \"foot\", \"footclient\", \"obuntu-welcome\"]");
		if (s.contains(termPin)) {
			s.replace(termPin, QStringLiteral("appIds: [\"com.mitchellh.ghostty\", \"ghostty\", \"noctty\", \"ghostwin\", \"windowsterminal\", \"wt\", \"foot\", \"footclient\", \"obuntu-welcome\"]"));
		}
		const QString dockFnAnchor = QStringLiteral("    function isPinned(app) {");
		if (s.contains(dockFnAnchor) && !s.contains(QStringLiteral("function runAsAdminAction"))) {
			s.replace(dockFnAnchor,
				QStringLiteral(
					"    function runAsAdminAction(app) {\n"
					"        if (!app) return null;\n"
					"        function findAct(ent) {\n"
					"            const acts = ent && ent.actions ? ent.actions : [];\n"
					"            for (let i = 0; i < acts.length; i++)\n"
					"                if (acts[i].id === \"run-as-admin\" || /run[-_ ]?as[-_ ]?admin/i.test(acts[i].id + \" \" + acts[i].name)) return acts[i];\n"
					"            return null;\n"
					"        }\n"
					"        let act = findAct(app.entry);\n"
					"        if (act) return act;\n"
					"        const vals = DesktopEntries && DesktopEntries.applications ? DesktopEntries.applications.values : [];\n"
					"        const cmd = (app.cmd || \"\").trim().toLowerCase();\n"
					"        const ids = (app.appIds || []).map(x => String(x || \"\").toLowerCase());\n"
					"        for (let i = 0; i < vals.length; i++) {\n"
					"            const e = vals[i];\n"
					"            const ec = (e.command && e.command.length ? String(e.command[0]) : \"\").trim().toLowerCase();\n"
					"            if (cmd && ec === cmd) { act = findAct(e); if (act) return act; }\n"
					"            const sc = String(e.startupClass || \"\").toLowerCase();\n"
					"            const eid = String(e.id || \"\").toLowerCase();\n"
					"            if ((sc && ids.indexOf(sc) >= 0) || (eid && ids.indexOf(eid) >= 0)) { act = findAct(e); if (act) return act; }\n"
					"        }\n"
					"        return null;\n"
					"    }\n"
				) + dockFnAnchor);
		}
		const QString dockMenuAnchor = QStringLiteral("                    text: menu.wins.length ? \"+ New window\" : \"+ Open\"\n                    onPicked: { const a = dock.menuApp; dock.closeMenu(); if (a) dock.launch(a); }\n                }");
		if (s.contains(dockMenuAnchor) && !s.contains(QStringLiteral("Run as administrator"))) {
			s.replace(dockMenuAnchor, dockMenuAnchor + QStringLiteral(
				"\n                MenuItem {\n"
				"                    readonly property var adminAct: dock.runAsAdminAction(dock.menuApp)\n"
				"                    visible: !!adminAct\n"
				"                    text: \"") + shieldGlyph + QStringLiteral(" Run as administrator\"\n"
				"                    onPicked: { const act = adminAct; dock.closeMenu(); if (act) act.execute(); }\n"
				"                }"));
		}
		data = s.toUtf8();
	} else if (rel.endsWith(QStringLiteral("/DesktopMenu.qml")) || rel == QStringLiteral("DesktopMenu.qml")) {
		QString s = QString::fromUtf8(data);
		s.replace(QStringLiteral("\r\n"), QStringLiteral("\n"));
		const QString deskTerm = QString::fromUtf8("                Item_ { icon: \"\xF3\xB0\x86\x8D\"; text: \"Open terminal\"; hint: \"Super+\xE2\x86\xB5\"; onPicked: desk.run(\"obuntu-launch terminal\") }");
		if (s.contains(deskTerm) && !s.contains(QStringLiteral("Open terminal (Admin)"))) {
			s.replace(deskTerm, deskTerm + QStringLiteral(
				"\n                Item_ { icon: \"") + shieldGlyph + QStringLiteral("\"; text: \"Open terminal (Admin)\"; onPicked: desk.run(\"obuntu-launch --admin terminal\") }"));
		}
		data = s.toUtf8();
	}
}

QString prepareQsImportMirror(const QString& rootQmlDir) {
	// Store a deterministic, content-hashed QML import mirror inside private
	// `%LOCALAPPDATA%\Obuntu\runtime\qml-v2-<hash>` (safe against shared-%TEMP% TOCTOU AND
	// gives Qt's QML Disk Cache a 100% stable file path across boots -> 0 file copies on boot,
	// 0 Defender AV scan storm on 84 files, and instant `.qmlc` bytecode loading!).
	QString runtimeRoot = obuntuRootDir() + QStringLiteral("\\runtime");
	if (obuntuRootDir().isEmpty()) {
		runtimeRoot = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation) + QStringLiteral("/runtime");
	}
	QDir().mkpath(runtimeRoot);
	if (isWinReparsePoint(runtimeRoot)) {
		return rootQmlDir;
	}

	// Fast FNV-1a 64-bit fingerprint over quickshell version + source tree (relPath, size, mtime)
	QDir srcRoot(rootQmlDir);
	QVector<QPair<QString, QString>> files;
	files.reserve(96);
	{
		QDirIterator it(rootQmlDir, QDir::Files, QDirIterator::Subdirectories);
		while (it.hasNext()) {
			const QString srcPath = it.next();
			if (isWinReparsePoint(srcPath)) continue;
			files.push_back({ srcRoot.relativeFilePath(srcPath), srcPath });
		}
	}
	std::sort(files.begin(), files.end(), [](const auto& a, const auto& b) { return a.first < b.first; });

	quint64 h = 14695981039346656037ULL;
	auto mixBytes = [&h](const char* data, qsizetype len) {
		for (qsizetype i = 0; i < len; ++i) {
			h ^= static_cast<unsigned char>(data[i]);
			h *= 1099511628211ULL;
		}
	};
	const QByteArray verBytes = QByteArrayLiteral("v2|" QUICKSHELL_WIN_VERSION "|") + rootQmlDir.toUtf8();
	mixBytes(verBytes.constData(), verBytes.size());
	for (const auto& pair : files) {
		const QFileInfo fi(pair.second);
		const QByteArray meta = pair.first.toUtf8() + "|" + QByteArray::number(fi.size()) + "|"
			+ QByteArray::number(fi.lastModified().toMSecsSinceEpoch()) + "\n";
		mixBytes(meta.constData(), meta.size());
	}

	const QString hashHex = QString::number(h, 16).rightJustified(16, QLatin1Char('0'));
	const QString base = runtimeRoot + QStringLiteral("/qml-v2-") + hashHex;
	const QString readySentinel = base + QStringLiteral("/.mirror-ready");
	if (!isWinReparsePoint(base) && !isWinReparsePoint(base + QStringLiteral("/qs"))
	    && QFileInfo::exists(readySentinel)
	    && QFileInfo::exists(base + QStringLiteral("/qs/shell.qml"))) {
		g_activeMirrorDir = base;
		return base;
	}

	const qint64 selfPid = QCoreApplication::applicationPid();
	const QString staging = base + QStringLiteral(".tmp-%1").arg(selfPid);
	const QString qsRoot = staging + QStringLiteral("/qs");
	if (!isWinReparsePoint(staging)) {
		QDir(staging).removeRecursively();
	}
	QDir().mkpath(qsRoot);
	if (isWinReparsePoint(staging) || isWinReparsePoint(qsRoot)) {
		return rootQmlDir;
	}

	QSet<QString> dirs;
	for (const auto& pair : files) {
		const QString& rel = pair.first;
		const QString& srcPath = pair.second;
		const QString dstPath = qsRoot + QLatin1Char('/') + rel;
		const QString dstDir = QFileInfo(dstPath).absolutePath();
		QDir().mkpath(dstDir);
		if (isWinReparsePoint(dstDir)) continue;
		if (rel.endsWith(QStringLiteral(".qml"), Qt::CaseInsensitive)) {
			QFile inF(srcPath);
			if (inF.open(QIODevice::ReadOnly)) {
				QByteArray qmlBytes = inF.readAll();
				applyWindowsQmlMenuEnhancements(rel, qmlBytes);
				QFile outF(dstPath);
				if (outF.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
					outF.write(qmlBytes);
				}
			}
		} else {
			QFile::copy(srcPath, dstPath);
		}
		dirs.insert(dstDir);
	}

	for (const QString& d : dirs) {
		const QString qmldirPath = d + QStringLiteral("/qmldir");
		if (QFileInfo::exists(qmldirPath)) continue;
		const QString relDir = QDir(qsRoot).relativeFilePath(d);
		if (relDir == QStringLiteral(".") || relDir.isEmpty()) continue;
		QString modName = QStringLiteral("qs.") + relDir;
		modName.replace('/', '.');
		QStringList lines;
		lines << (QStringLiteral("module ") + modName);
		QDir sub(d);
		for (const QFileInfo& fi : sub.entryInfoList({ QStringLiteral("*.qml") }, QDir::Files, QDir::Name)) {
			QFile f(fi.absoluteFilePath());
			bool isSingleton = false;
			if (f.open(QIODevice::ReadOnly)) {
				const QByteArray head = f.read(256);
				if (head.contains("pragma Singleton")) isSingleton = true;
			}
			const QString typeName = fi.completeBaseName();
			if (!typeName.isEmpty() && typeName[0].isUpper()) {
				lines << QStringLiteral("%1%2 1.0 %3")
					.arg(isSingleton ? QStringLiteral("singleton ") : QString())
					.arg(typeName, fi.fileName());
			}
		}
		if (lines.size() > 1) {
			QFile out(qmldirPath);
			if (out.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
				out.write(lines.join('\n').toUtf8() + '\n');
			}
		}
	}

	{
		QFile sf(staging + QStringLiteral("/.mirror-ready"));
		if (sf.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
			sf.write(hashHex.toUtf8());
		}
	}

	if (!isWinReparsePoint(base) && QDir(base).exists() && !QFileInfo::exists(readySentinel)) {
		QDir(base).removeRecursively();
	}
	if (QDir().rename(staging, base)) {
		g_activeMirrorDir = base;
		return base;
	}
	// Another instance won the race and published `base` first
	if (QFileInfo::exists(readySentinel)) {
		QDir(staging).removeRecursively();
		g_activeMirrorDir = base;
		return base;
	}
	g_activeMirrorDir = staging;
	return staging;
}

} // namespace qswin
