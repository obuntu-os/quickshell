#include "qs_windows.h"

#include <QCoreApplication>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLocalSocket>
#include <QMetaMethod>
#include <QQmlContext>
#include <QQmlEngine>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QUrl>

#ifdef _WIN32
#include <winsock2.h>
#include <windows.h>
#include <objbase.h>
#include <shellapi.h>
#include <dwmapi.h>
#include <mmdeviceapi.h>
#include <endpointvolume.h>
#include <wlanapi.h>
#include <iphlpapi.h>
#include <cmath>
#endif

namespace qswin {

namespace {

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

QString resolveWindowsCommand(const QString& cmd, QStringList& args) {
	QString effectiveCmd = cmd;
	QStringList effectiveArgs = args;

	// Never let Linux `bash -lc "..."` / `sh -c "..."` hit WSL C:\Windows\System32\bash.exe.
	// Unwrap simple shell command lines directly to Obuntu's native binaries & shims.
	if ((effectiveCmd == QStringLiteral("bash") || effectiveCmd == QStringLiteral("sh"))
	    && effectiveArgs.size() >= 2
	    && (effectiveArgs[0] == QStringLiteral("-c") || effectiveArgs[0] == QStringLiteral("-lc"))) {
		const QString script = effectiveArgs[1].trimmed();
		// If it's a single simple command (no pipes/semicolons/redirects/subshells), unwrap cleanly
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

	const QString localAppData = qEnvironmentVariable("LOCALAPPDATA");
	const QString obuntuBin = localAppData + QStringLiteral("\\Obuntu\\bin");
	const QString linuxBin = localAppData + QStringLiteral("\\Obuntu\\linux-bin");

	// Fast-path: invoke Obuntu CLI shims directly via `obuntu-win.exe linux exec <cmd>` (zero cmd.exe middleman!)
	const QString obuntuWinExe = obuntuBin + QStringLiteral("\\obuntu-win.exe");
	if (QFileInfo::exists(obuntuWinExe)
	    && QFileInfo::exists(linuxBin + QStringLiteral("\\") + effectiveCmd + QStringLiteral(".cmd"))) {
		QStringList direct = { QStringLiteral("linux"), QStringLiteral("exec"), effectiveCmd };
		direct.append(effectiveArgs);
		args = direct;
		return obuntuWinExe;
	}

	// Resolve `obuntu-*`, `flea`, `quickshell`, `qs`, `wpctl`, `nmcli`, etc. from Obuntu's native bin/shim dirs first
	const QStringList candidates = {
		obuntuBin + QStringLiteral("\\") + effectiveCmd + QStringLiteral(".exe"),
		linuxBin + QStringLiteral("\\") + effectiveCmd + QStringLiteral(".cmd"),
		linuxBin + QStringLiteral("\\") + effectiveCmd + QStringLiteral(".exe"),
	};
	for (const auto& c : candidates) {
		if (QFileInfo::exists(c)) {
			if (c.endsWith(QStringLiteral(".cmd"), Qt::CaseInsensitive)) {
				QStringList wrapped = { QStringLiteral("/C"), c };
				wrapped.append(effectiveArgs);
				args = wrapped;
				return QStringLiteral("cmd.exe");
			}
			args = effectiveArgs;
			return c;
		}
	}
	args = effectiveArgs;
	return effectiveCmd;
}

void startDetachedNoWindow(const QString& prog, const QStringList& args) {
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
quint64 fileTimeToU64(const FILETIME& ft) {
	return (static_cast<quint64>(ft.dwHighDateTime) << 32) | static_cast<quint64>(ft.dwLowDateTime);
}

QString queryWindowsVolumeText() {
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

void queryWindowsNetwork(QString& netText, QString& tsState, bool& vpnUp) {
	netText.clear();
	tsState.clear();
	vpnUp = false;

	// 1. Native Win32 Wi-Fi SSID via wlanapi.dll (<1 ms, zero subprocess)
	DWORD ver = 0;
	HANDLE hClient = nullptr;
	if (WlanOpenHandle(2, nullptr, &ver, &hClient) == ERROR_SUCCESS && hClient) {
		PWLAN_INTERFACE_INFO_LIST pIfList = nullptr;
		if (WlanEnumInterfaces(hClient, nullptr, &pIfList) == ERROR_SUCCESS && pIfList) {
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
		}
		WlanCloseHandle(hClient, nullptr);
	}

	// 2. Active Ethernet / Tailscale / VPN detection via GetAdaptersAddresses (<1 ms)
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
#endif

} // namespace

// ============================================================================
// QsScreen
// ============================================================================
QsScreen::QsScreen(QScreen* s, QObject* parent) : QObject(parent), m_screen(s) {
	if (m_screen) {
		connect(m_screen, &QScreen::geometryChanged, this, &QsScreen::geometryChanged);
	}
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
	m_delegate = d;
	emit delegateChanged();
	if (m_complete) rebuild();
}

void Variants::componentComplete() {
	m_complete = true;
	rebuild();
}

void Variants::rebuild() {
	for (auto* o : m_owned) {
		if (auto* w = qobject_cast<QWindow*>(o)) w->close();
		o->deleteLater();
	}
	m_owned.clear();
	m_instances.clear();
	if (!m_delegate) {
		emit instancesChanged();
		return;
	}
	QVariantList items;
	if (m_model.canConvert<QVariantList>()) {
		items = m_model.toList();
	} else if (m_model.canConvert<int>()) {
		int n = m_model.toInt();
		for (int i = 0; i < n; ++i) items.append(i);
	}
	auto* baseCtx = qmlContext(this);
	for (int i = 0; i < items.size(); ++i) {
		auto* ctx = new QQmlContext(baseCtx ? baseCtx : qmlEngine(this)->rootContext(), this);
		ctx->setContextProperty(QStringLiteral("modelData"), items[i]);
		ctx->setContextProperty(QStringLiteral("index"), i);
		QVariantMap props;
		props.insert(QStringLiteral("modelData"), items[i]);
		QObject* obj = m_delegate->createWithInitialProperties(props, ctx);
		if (!obj) {
			obj = m_delegate->create(ctx);
		}
		if (obj) {
			obj->setParent(this);
			m_owned.append(obj);
			m_instances.append(QVariant::fromValue(obj));
		}
	}
	emit instancesChanged();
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
// PanelWindow (Native Win32 AppBar + WS_EX_TOPMOST + WS_EX_NOACTIVATE)
// ============================================================================
PanelWindow::PanelWindow(QWindow* parent)
	: QQuickWindow(parent), m_anchors(new QsAnchors(this)), m_margins(new QsMargins(this)) {
	setFlags(Qt::FramelessWindowHint | Qt::Tool | Qt::WindowStaysOnTopHint | Qt::WindowDoesNotAcceptFocus);
	setColor(Qt::transparent);
	connect(m_anchors, &QsAnchors::changed, this, &PanelWindow::syncGeometry);
	connect(m_margins, &QsMargins::changed, this, &PanelWindow::syncGeometry);
	QTimer::singleShot(0, this, &PanelWindow::syncGeometry);
}

PanelWindow::~PanelWindow() {
	unregisterAppBar();
}

QQmlListProperty<QObject> PanelWindow::data() {
	return QQmlListProperty<QObject>(this, &m_nonVisual, &appendWindowChild, &countObjects, &atObject, &clearObjects);
}

void PanelWindow::setQsScreen(QsScreen* s) {
	if (m_qsScreen != s) {
		m_qsScreen = s;
		if (s && s->raw()) setScreen(s->raw());
		emit qsScreenChanged();
		syncGeometry();
	}
}

void PanelWindow::setExclusiveZone(int z) {
	if (m_exclusiveZone != z) {
		m_exclusiveZone = z;
		emit layoutChanged();
		syncGeometry();
	}
}

void PanelWindow::setAboveWindows(bool v) {
	if (m_aboveWindows != v) {
		m_aboveWindows = v;
		emit layoutChanged();
		applyWin32PanelFlags();
	}
}

void PanelWindow::setFocusable(bool v) {
	if (m_focusable != v) {
		m_focusable = v;
		emit layoutChanged();
		applyWin32PanelFlags();
	}
}

void PanelWindow::setImplicitWidth(int w) {
	if (m_implicitWidth != w) {
		m_implicitWidth = w;
		emit layoutChanged();
		syncGeometry();
	}
}

void PanelWindow::setImplicitHeight(int h) {
	if (m_implicitHeight != h) {
		m_implicitHeight = h;
		emit layoutChanged();
		syncGeometry();
	}
}

void PanelWindow::syncGeometry() {
	QScreen* sc = (m_qsScreen && m_qsScreen->raw()) ? m_qsScreen->raw() : QGuiApplication::primaryScreen();
	if (!sc) return;
	const QRect sg = sc->geometry();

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

	QRect target(x, y, w, h);
	setGeometry(target);
	if (isVisible()) {
		applyWin32PanelFlags();
		registerAppBarIfNeeded(target);
	}
}

void PanelWindow::showEvent(QShowEvent* ev) {
	QQuickWindow::showEvent(ev);
	syncGeometry();
}

void PanelWindow::applyWin32PanelFlags() {
#ifdef _WIN32
	HWND hwnd = reinterpret_cast<HWND>(winId());
	if (!hwnd) return;
	LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
	ex |= WS_EX_TOOLWINDOW | WS_EX_TOPMOST;
	if (!m_focusable) ex |= WS_EX_NOACTIVATE;
	else ex &= ~WS_EX_NOACTIVATE;
	SetWindowLongPtrW(hwnd, GWL_EXSTYLE, ex);
	SetWindowPos(hwnd, m_aboveWindows ? HWND_TOPMOST : HWND_BOTTOM, 0, 0, 0, 0,
	             SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_FRAMECHANGED);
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
	const qreal dpr = devicePixelRatio();
	APPBARDATA abd{};
	abd.cbSize = sizeof(APPBARDATA);
	abd.hWnd = hwnd;
	abd.uEdge = m_anchors->bottom() && !m_anchors->top() ? ABE_BOTTOM : ABE_TOP;
	abd.rc.left = static_cast<LONG>(r.left() * dpr);
	abd.rc.top = static_cast<LONG>(r.top() * dpr);
	abd.rc.right = static_cast<LONG>((r.left() + r.width()) * dpr);
	abd.rc.bottom = static_cast<LONG>((r.top() + r.height()) * dpr);
	if (!m_appbarRegistered) {
		SHAppBarMessage(ABM_NEW, &abd);
		m_appbarRegistered = true;
	}
	SHAppBarMessage(ABM_QUERYPOS, &abd);
	SHAppBarMessage(ABM_SETPOS, &abd);
#else
	Q_UNUSED(r);
#endif
}

void PanelWindow::unregisterAppBar() {
#ifdef _WIN32
	if (!m_appbarRegistered) return;
	HWND hwnd = reinterpret_cast<HWND>(winId());
	if (hwnd) {
		APPBARDATA abd{};
		abd.cbSize = sizeof(APPBARDATA);
		abd.hWnd = hwnd;
		SHAppBarMessage(ABM_REMOVE, &abd);
	}
	m_appbarRegistered = false;
#endif
}

// ============================================================================
// FloatingWindow (Native DWM Dark Mode + Rounded Corners)
// ============================================================================
FloatingWindow::FloatingWindow(QWindow* parent) : QQuickWindow(parent) {
	resize(m_implicitWidth, m_implicitHeight);
}

QQmlListProperty<QObject> FloatingWindow::data() {
	return QQmlListProperty<QObject>(this, &m_nonVisual, &appendWindowChild, &countObjects, &atObject, &clearObjects);
}

void FloatingWindow::setImplicitWidth(int w) {
	m_implicitWidth = qMax(100, w);
	resize(m_implicitWidth, m_implicitHeight);
	emit layoutChanged();
}

void FloatingWindow::setImplicitHeight(int h) {
	m_implicitHeight = qMax(100, h);
	resize(m_implicitWidth, m_implicitHeight);
	emit layoutChanged();
}

void FloatingWindow::showEvent(QShowEvent* ev) {
	QQuickWindow::showEvent(ev);
#ifdef _WIN32
	HWND hwnd = reinterpret_cast<HWND>(winId());
	if (hwnd) {
		BOOL dark = TRUE;
		DwmSetWindowAttribute(hwnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof(dark));
		DWORD pref = 2 /* DWMWCP_ROUND */;
		DwmSetWindowAttribute(hwnd, 33 /* DWMWA_WINDOW_CORNER_PREFERENCE */, &pref, sizeof(pref));
	}
#endif
}

// ============================================================================
// PopupWindow
// ============================================================================
PopupWindow::PopupWindow(QWindow* parent)
	: QQuickWindow(parent), m_anchor(new QsPopupAnchor(this)) {
	setFlags(Qt::FramelessWindowHint | Qt::Popup | Qt::WindowStaysOnTopHint);
	setColor(Qt::transparent);
	connect(m_anchor, &QsPopupAnchor::changed, this, &PopupWindow::reposition);
}

QQmlListProperty<QObject> PopupWindow::data() {
	return QQmlListProperty<QObject>(this, &m_nonVisual, &appendWindowChild, &countObjects, &atObject, &clearObjects);
}

void PopupWindow::setImplicitWidth(int w) {
	m_implicitWidth = qMax(1, w);
	resize(m_implicitWidth, m_implicitHeight);
	emit layoutChanged();
}

void PopupWindow::setImplicitHeight(int h) {
	m_implicitHeight = qMax(1, h);
	resize(m_implicitWidth, m_implicitHeight);
	emit layoutChanged();
}

void PopupWindow::reposition() {
	QPoint base(100, 32);
	if (m_anchor->item() && m_anchor->item()->window()) {
		QPointF pt = m_anchor->item()->mapToGlobal(QPointF(m_anchor->rect()->x(), m_anchor->rect()->y()));
		base = pt.toPoint();
	} else if (m_anchor->window()) {
		base = m_anchor->window()->position() + QPoint(static_cast<int>(m_anchor->rect()->x()), static_cast<int>(m_anchor->rect()->y()));
	}
	setGeometry(base.x(), base.y(), qMax(1, m_implicitWidth), qMax(1, m_implicitHeight));
}

void PopupWindow::showEvent(QShowEvent* ev) {
	reposition();
	QQuickWindow::showEvent(ev);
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
		// Wait for componentComplete() so QML property evaluation order (`running: true` before `command: [...]`) never drops barstat.py!
		return;
	}
	if (r) startProc();
	else stopProc();
}

void QsProcess::componentComplete() {
	m_complete = true;
	if (m_running && !m_proc && !m_builtinTimer && !m_command.isEmpty()) {
		startProc();
	}
}

void QsProcess::startDetached() {
	if (m_command.isEmpty()) return;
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

void QsProcess::emitBarstatSample() {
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
	int memPct = 0;
	MEMORYSTATUSEX ms{};
	ms.dwLength = sizeof(ms);
	if (GlobalMemoryStatusEx(&ms)) {
		memPct = qBound(0, static_cast<int>(ms.dwMemoryLoad), 100);
	}
	const QByteArray line = QStringLiteral("{\"cpu\":%1,\"mem\":%2,\"gpus\":[]}\n")
		.arg(cpuPct).arg(memPct).toUtf8();
	emitStdoutBytes(line, false);
#endif
}

bool QsProcess::tryStartBuiltinWindowsProc() {
#ifdef _WIN32
	if (m_command.isEmpty()) return false;
	const QString joined = m_command.join(QLatin1Char(' '));

	// 1. Native in-process TopBar live CPU/RAM streamer (replaces Linux /usr/local/lib/obuntu/system/barstat.py)
	if (joined.contains(QStringLiteral("barstat.py"))) {
		int sec = 3;
		if (m_command.size() >= 3) {
			bool ok = false;
			int parsed = m_command.last().toInt(&ok);
			if (ok && parsed >= 1 && parsed <= 60) sec = parsed;
		}
		m_hasCpuBaseline = false;
		m_builtinTimer = new QTimer(this);
		connect(m_builtinTimer, &QTimer::timeout, this, &QsProcess::emitBarstatSample);
		m_builtinTimer->start(sec * 1000);
		emit started();
		// Prime CPU baseline immediately and emit first real differential sample 350 ms later
		emitBarstatSample();
		QTimer::singleShot(350, this, [this]() {
			if (m_running && m_builtinTimer) emitBarstatSample();
		});
		return true;
	}

	// 2. Native in-process TopBar status poll (vol|net|bat|dic|ail|awk_lbl|ts|vpn|bat_st) & battery monitor
	if ((m_command.first() == QStringLiteral("bash") || m_command.first() == QStringLiteral("sh"))
	    && joined.contains(QStringLiteral("/sys/class/power_supply/BAT"))) {
		const bool fullStatus = joined.contains(QStringLiteral("wpctl get-volume"));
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
				const QString aiActivePath = qEnvironmentVariable("LOCALAPPDATA")
					+ QStringLiteral("\\Obuntu\\ai\\active.json");
				const QString ail = QFileInfo::exists(aiActivePath) ? QStringLiteral("1") : QStringLiteral("0");
				out = QStringLiteral("%1|%2|%3|0|%4||%5|%6|%7\n")
					.arg(vol, net, bat, ail, ts, vpnUp ? QStringLiteral("1") : QStringLiteral("0"), batSt)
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

	// 3. Dock sysBrowserProc (`obuntu-default-apps sync; xdg-settings get default-web-browser`)
	if (joined.contains(QStringLiteral("xdg-settings get default-web-browser"))) {
		emit started();
		QTimer::singleShot(0, this, [this]() {
			if (!m_running) return;
			const QString browserPath = qEnvironmentVariable("LOCALAPPDATA")
				+ QStringLiteral("\\Obuntu\\current\\browser.json");
			QString desktop = QStringLiteral("zen.desktop");
			QFile f(browserPath);
			if (f.open(QIODevice::ReadOnly)) {
				const auto obj = QJsonDocument::fromJson(f.readAll()).object();
				const QString id = obj.value(QStringLiteral("active_browser")).toString().trimmed();
				if (!id.isEmpty()) desktop = id + QStringLiteral(".desktop");
			}
			emitStdoutBytes((desktop + QLatin1Char('\n')).toUtf8(), true);
			m_running = false;
			emit runningChanged();
			emit exited(0, 0);
		});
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
		m_running = false;
		emit runningChanged();
		emit exited(code, static_cast<int>(st));
	});
	connect(m_proc, &QProcess::errorOccurred, this, [this](QProcess::ProcessError) {
		m_running = false;
		emit runningChanged();
		emit exited(127, 0);
	});

	QStringList args = m_command.mid(1);
	QString prog = resolveWindowsCommand(m_command.first(), args);
	m_proc->start(prog, args);
}

void QsProcess::stopProc() {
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

FileView::FileView(QObject* parent) : QObject(parent) {
	connect(&m_watcher, &QFileSystemWatcher::fileChanged, this, [this]() {
		attachWatch();
		emit fileChanged();
	});
}

void FileView::setPath(const QString& p) {
	if (m_path != p) {
		m_path = p;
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
	if (!m_watcher.files().isEmpty()) m_watcher.removePaths(m_watcher.files());
	if (m_watch && !m_path.isEmpty() && QFileInfo::exists(m_path)) {
		m_watcher.addPath(m_path);
	}
}

void FileView::reload() {
	if (m_path.isEmpty()) return;
	QFile f(m_path);
	if (!f.open(QIODevice::ReadOnly)) {
		emit loadFailed(1);
		return;
	}
	m_text = QString::fromUtf8(f.readAll());
	attachWatch();
	emit loaded();
}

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
			QVariant ret;
			if (args.isEmpty()) {
				bool ran = m.invoke(h, Qt::DirectConnection, Q_RETURN_ARG(QVariant, ret));
				if (!ran) ran = m.invoke(h, Qt::DirectConnection);
				if (ok) *ok = ran;
				return ret;
			}
			QVariant a0 = args.value(0);
			bool ran = m.invoke(h, Qt::DirectConnection, Q_ARG(QVariant, a0));
			if (ok) *ok = ran;
			return ret;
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
	for (auto* s : m_owned) s->deleteLater();
	m_owned.clear();
	m_screens.clear();
	for (auto* raw : QGuiApplication::screens()) {
		auto* s = new QsScreen(raw, this);
		m_owned.append(s);
		m_screens.append(QVariant::fromValue(s));
	}
	emit screensChanged();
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
		return qEnvironmentVariable("LOCALAPPDATA").replace('\\', '/') + QStringLiteral("/Obuntu/state");
	}
	return {};
}

void QuickshellSingleton::execDetached(const QVariant& argv) const {
	QStringList list;
	if (argv.canConvert<QStringList>()) list = argv.toStringList();
	else if (argv.canConvert<QString>()) list = QProcess::splitCommand(argv.toString());
	if (list.isEmpty()) return;
	QStringList args = list.mid(1);
	QString prog = resolveWindowsCommand(list.first(), args);
	startDetachedNoWindow(prog, args);
}

QString QuickshellSingleton::iconPath(const QString& name, const QVariant& fallback) const {
	if (QFileInfo::exists(name)) return QUrl::fromLocalFile(name).toString();
	if (fallback.typeId() == QMetaType::QString) return fallback.toString();
	return {};
}

// ============================================================================
// HyprlandSingleton (Talks natively to obuntu-win-wm.exe over \\.\pipe\obuntu-win-wm)
// ============================================================================
HyprToplevel::HyprToplevel(const QString& addr, const QString& title, const QString& appId,
                           bool focused, HyprWorkspace* ws, QObject* parent)
	: QObject(parent), m_addr(addr), m_title(title), m_appId(appId), m_focused(focused), m_ws(ws) {
	m_ipc.insert(QStringLiteral("address"), addr);
	m_ipc.insert(QStringLiteral("title"), title);
	m_ipc.insert(QStringLiteral("class"), appId);
	m_ipc.insert(QStringLiteral("initialClass"), appId);
	if (ws) {
		QVariantMap wm;
		wm.insert(QStringLiteral("id"), ws->id());
		wm.insert(QStringLiteral("name"), ws->name());
		m_ipc.insert(QStringLiteral("workspace"), wm);
	}
}

void HyprToplevel::activate() {
#ifdef _WIN32
	bool ok = false;
	qulonglong h = m_addr.toULongLong(&ok, 16);
	if (ok && h) {
		// First ask obuntu-win-wm to switch workspace & uncloak if minimized or on another workspace!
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
		PostMessageW(reinterpret_cast<HWND>(static_cast<uintptr_t>(h)), WM_CLOSE, 0, 0);
	}
#endif
}

HyprlandSingleton::HyprlandSingleton(QObject* parent)
	: QObject(parent),
	  m_workspaces(new ObjectModel(this)),
	  m_toplevels(new ObjectModel(this)),
	  m_monitors(new ObjectModel(this)) {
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
	m_workspaces->setValues(wsVars);

	QString monName = QGuiApplication::primaryScreen()
		? QGuiApplication::primaryScreen()->name()
		: QStringLiteral("DISPLAY1");
	m_monitor = new HyprMonitor(monName, this);
	m_monitor->setActiveWorkspace(m_focusedWs);
	m_monitors->setValues({ QVariant::fromValue(m_monitor) });

	connect(&m_poll, &QTimer::timeout, this, &HyprlandSingleton::pollWm);
	m_poll.start(500);
	QTimer::singleShot(50, this, &HyprlandSingleton::pollWm);
}

QByteArray HyprlandSingleton::sendPipeRaw(const QByteArray& line) {
#ifdef _WIN32
	HANDLE h = CreateFileW(L"\\\\.\\pipe\\obuntu-win-wm", GENERIC_READ | GENERIC_WRITE,
	                       0, nullptr, OPEN_EXISTING, 0, nullptr);
	if (h == INVALID_HANDLE_VALUE) return {};
	DWORD written = 0;
	QByteArray payload = line.endsWith('\n') ? line : (line + '\n');
	WriteFile(h, payload.constData(), static_cast<DWORD>(payload.size()), &written, nullptr);
	QByteArray buf(16384, '\0');
	DWORD readN = 0;
	QByteArray out;
	if (ReadFile(h, buf.data(), static_cast<DWORD>(buf.size()), &readN, nullptr) && readN > 0) {
		out = buf.left(static_cast<int>(readN));
	}
	CloseHandle(h);
	return out;
#else
	Q_UNUSED(line);
	return {};
#endif
}

QJsonObject HyprlandSingleton::sendPipeJson(const QByteArray& line) {
	QByteArray raw = sendPipeRaw(line);
	if (raw.isEmpty()) return {};
	auto doc = QJsonDocument::fromJson(raw);
	return doc.isObject() ? doc.object() : QJsonObject{};
}

void HyprlandSingleton::pollWm() {
	QByteArray raw = sendPipeRaw(R"({"cmd":"get_state"})");
	if (raw.isEmpty() || raw == m_lastRawState) {
		// Unchanged WM state -> ZERO allocations, ZERO deleteLater() leaks, ZERO QML repaints!
		return;
	}
	m_lastRawState = raw;
	auto doc = QJsonDocument::fromJson(raw);
	QJsonObject st = doc.isObject() ? doc.object().value(QStringLiteral("state")).toObject() : QJsonObject{};
	if (st.isEmpty()) return;

	int activeWs = st.value(QStringLiteral("active_workspace")).toInt(1);
	for (auto* ws : m_wsList) {
		bool f = (ws->id() == activeWs);
		ws->setFocused(f);
		if (f) m_focusedWs = ws;
	}
	m_monitor->setActiveWorkspace(m_focusedWs);

	for (auto* t : m_ownedTops) t->deleteLater();
	m_ownedTops.clear();
	m_activeTop = nullptr;

	QVariantList allTops;
	QHash<int, QVariantList> perWs;
	for (const auto& v : st.value(QStringLiteral("windows")).toArray()) {
		QJsonObject w = v.toObject();
		qulonglong hwnd = static_cast<qulonglong>(w.value(QStringLiteral("hwnd")).toDouble());
		QString addr = QString::number(hwnd, 16);
		QString title = w.value(QStringLiteral("title")).toString();
		QString appId = w.value(QStringLiteral("process_name")).toString();
		if (appId.endsWith(QStringLiteral(".exe"), Qt::CaseInsensitive)) appId.chop(4);
		int wsId = w.value(QStringLiteral("workspace")).toInt(1);
		bool focused = w.value(QStringLiteral("focused")).toBool(false);
		HyprWorkspace* wsPtr = (wsId >= 1 && wsId <= m_wsList.size()) ? m_wsList[wsId - 1] : m_focusedWs;
		auto* top = new HyprToplevel(addr, title, appId, focused, wsPtr, this);
		m_ownedTops.append(top);
		allTops.append(QVariant::fromValue(top));
		perWs[wsId].append(QVariant::fromValue(top));
		if (focused) m_activeTop = top;
	}
	for (auto* ws : m_wsList) {
		ws->toplevels()->setValues(perWs.value(ws->id()));
	}
	m_toplevels->setValues(allTops);
	emit stateChanged();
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
	} else if (r == QStringLiteral("killactive")) {
		if (m_activeTop) m_activeTop->close();
	} else if (r.startsWith(QStringLiteral("exec "))) {
		QString cmd = r.mid(5).trimmed();
		QStringList parts = QProcess::splitCommand(cmd);
		if (!parts.isEmpty()) {
			QStringList args = parts.mid(1);
			QString prog = resolveWindowsCommand(parts.first(), args);
			startDetachedNoWindow(prog, args);
		}
	}
}

void HyprlandSingleton::refreshWorkspaces() { pollWm(); }
void HyprlandSingleton::refreshToplevels() { pollWm(); }

// ============================================================================
// UPowerDevice (Real Win32 GetSystemPowerStatus)
// ============================================================================
UPowerDevice::UPowerDevice(QObject* parent) : QObject(parent) { refresh(); }

void UPowerDevice::refresh() {
#ifdef _WIN32
	SYSTEM_POWER_STATUS sps{};
	if (GetSystemPowerStatus(&sps)) {
		m_present = (sps.BatteryFlag != 128 && sps.BatteryLifePercent <= 100);
		m_pct = m_present ? (static_cast<qreal>(sps.BatteryLifePercent) / 100.0) : 1.0;
		if (sps.ACLineStatus == 1) m_state = (sps.BatteryLifePercent >= 99) ? 4 : 1;
		else m_state = 2; // Discharging
		emit changed();
	}
#endif
}

UPowerSingleton::UPowerSingleton(QObject* parent) : QObject(parent), m_dev(new UPowerDevice(this)) {
	connect(&m_timer, &QTimer::timeout, m_dev, &UPowerDevice::refresh);
	m_timer.start(15000);
}

// ============================================================================
// QsIpcServer (`qs -p ... ipc call <target> <fn> [args]`)
// ============================================================================
QsIpcServer::QsIpcServer(QObject* parent) : QObject(parent) {}

void QsIpcServer::start(const QString& pipeName) {
	QLocalServer::removeServer(pipeName);
	if (!m_server.listen(pipeName)) return;
	connect(&m_server, &QLocalServer::newConnection, this, [this]() {
		while (auto* sock = m_server.nextPendingConnection()) {
			connect(sock, &QLocalSocket::readyRead, sock, [sock]() {
				auto line = sock->readLine().trimmed();
				auto doc = QJsonDocument::fromJson(line).object();
				QString target = doc.value(QStringLiteral("target")).toString();
				QString fn = doc.value(QStringLiteral("fn")).toString();
				QStringList args;
				for (const auto& a : doc.value(QStringLiteral("args")).toArray()) args.append(a.toString());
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
	auto* qs = new QuickshellSingleton(&engine);
	auto* hypr = new HyprlandSingleton(&engine);
	auto* tops = new ToplevelManagerSingleton(hypr, &engine);
	auto* desk = new DesktopEntriesSingleton(&engine);
	auto* upower = new UPowerSingleton(&engine);
	auto* powerProfiles = new PowerProfilesSingleton(&engine);
	auto* pw = new PipewireSingleton(&engine);
	auto* bt = new BluetoothSingleton(&engine);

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

QString prepareQsImportMirror(const QString& rootQmlDir) {
	const QString base = QStandardPaths::writableLocation(QStandardPaths::TempLocation)
		+ QStringLiteral("/obuntu-quickshell-imports");
	const QString qsRoot = base + QStringLiteral("/qs");
	QDir(qsRoot).removeRecursively();
	QDir().mkpath(qsRoot);

	QDir srcRoot(rootQmlDir);
	QDirIterator it(rootQmlDir, QDir::Files, QDirIterator::Subdirectories);
	QSet<QString> dirs;
	while (it.hasNext()) {
		const QString srcPath = it.next();
		const QString rel = srcRoot.relativeFilePath(srcPath);
		const QString dstPath = qsRoot + QLatin1Char('/') + rel;
		QDir().mkpath(QFileInfo(dstPath).absolutePath());
		QFile::copy(srcPath, dstPath);
		dirs.insert(QFileInfo(dstPath).absolutePath());
	}

	// Auto-synthesize implicit qmldir for subdirectories lacking one (so `pragma Singleton` Theme.qml / FocusGuard.qml work!)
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
	return base;
}

} // namespace qswin
