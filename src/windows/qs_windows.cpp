#include "qs_windows.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLocalSocket>
#include <QMetaMethod>
#include <QPainter>
#include <QQmlContext>
#include <QQmlEngine>
#include <QRegularExpression>
#include <QSet>
#include <QStandardPaths>
#include <QTimeZone>
#include <QUrl>

#ifdef _WIN32
#include <winsock2.h>
#include <windows.h>
#include <objbase.h>
#include <propsys.h>
#include <shellapi.h>
#include <dwmapi.h>
#include <mmdeviceapi.h>
#include <endpointvolume.h>
#include <wlanapi.h>
#include <iphlpapi.h>
#include <tlhelp32.h>
#include <psapi.h>
#include <powrprof.h>
#include <algorithm>
#include <cmath>
#include <memory>
#endif

namespace qswin {

namespace {

QQmlEngine* g_activeEngine = nullptr;
QTimer* g_trimTimer = nullptr;
HyprlandSingleton* g_hyprInstance = nullptr;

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
	if (s.contains(QStringLiteral("obuntu-dictate"))) {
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

	const QString obuntuBin = obuntuRootDir() + QStringLiteral("\\bin");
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

	// Resolve `flea`, `quickshell`, `qs`, etc. from Obuntu's native bin/shim dirs first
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
// Manually defined PKEY_Device_FriendlyName to avoid INITGUID linker conflicts
static const PROPERTYKEY kPkeyDeviceFriendlyName = {
	{ 0xa45c254e, 0xdf1c, 0x4efd, { 0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0 } },
	14
};

quint64 fileTimeToU64(const FILETIME& ft) {
	return (static_cast<quint64>(ft.dwHighDateTime) << 32) | static_cast<quint64>(ft.dwLowDateTime);
}

bool isWindowsSessionLocked() {
	HDESK desk = OpenInputDesktop(0, FALSE, DESKTOP_SWITCHDESKTOP);
	if (!desk) return true;
	wchar_t name[64] = {};
	DWORD needed = 0;
	bool locked = false;
	if (GetUserObjectInformationW(desk, UOI_NAME, name, sizeof(name), &needed)) {
		const QString dname = QString::fromWCharArray(name).toLower();
		locked = (dname != QStringLiteral("default"));
	}
	CloseDesktop(desk);
	return locked;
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
}

void queryWindowsNetwork(QString& netText, QString& tsState, bool& vpnUp) {
	netText.clear();
	tsState.clear();
	vpnUp = false;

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

	struct AppAgg {
		QString name;
		qint64 rssKb = 0;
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
					entry.count += 1;
					entry.pids.append(static_cast<qint64>(pe.th32ProcessID));
				}
				CloseHandle(hp);
			} while (Process32NextW(snap, &pe));
		}
		CloseHandle(snap);
	}

	QList<AppAgg> sorted = agg.values();
	std::sort(sorted.begin(), sorted.end(), [](const AppAgg& a, const AppAgg& b) {
		return a.rssKb > b.rssKb;
	});

	QJsonArray appsArr;
	for (int i = 0; i < qMin(12, sorted.size()); ++i) {
		const auto& a = sorted[i];
		QJsonObject o;
		o.insert(QStringLiteral("name"), a.name);
		o.insert(QStringLiteral("cpu"), 0.0);
		o.insert(QStringLiteral("rss_mb"), static_cast<int>(a.rssKb / 1024));
		o.insert(QStringLiteral("count"), a.count);
		o.insert(QStringLiteral("pids"), a.pids);
		o.insert(QStringLiteral("procs"), QJsonArray{});
		o.insert(QStringLiteral("mine"), a.mine);
		appsArr.append(o);
	}

	QJsonObject memObj;
	memObj.insert(QStringLiteral("pct"), memPct);
	memObj.insert(QStringLiteral("real_pct"), memPct);
	memObj.insert(QStringLiteral("used_mb"), usedMb);
	memObj.insert(QStringLiteral("real_used_mb"), usedMb);
	memObj.insert(QStringLiteral("total_mb"), totalMb);

	QJsonObject root;
	root.insert(QStringLiteral("cpu"), cpuPct);
	root.insert(QStringLiteral("cpus"), cpus);
	root.insert(QStringLiteral("uptime_s"), uptimeS);
	root.insert(QStringLiteral("mem"), memObj);
	root.insert(QStringLiteral("gpus"), QJsonArray{});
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
#endif

} // namespace

// ============================================================================
// Global memory trim & Linux path mapping helpers
// ============================================================================
void setActiveQmlEngine(QQmlEngine* engine) {
	g_activeEngine = engine;
}

void performMemoryTrim() {
	if (g_activeEngine) {
		g_activeEngine->collectGarbage();
		g_activeEngine->trimComponentCache();
	}
#ifdef _WIN32
	SetProcessWorkingSetSize(GetCurrentProcess(), static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1));
#endif
}

void scheduleIdleTrim() {
	if (!g_activeEngine) return;
	if (!g_trimTimer) {
		g_trimTimer = new QTimer(g_activeEngine);
		g_trimTimer->setSingleShot(true);
		QObject::connect(g_trimTimer, &QTimer::timeout, g_activeEngine, []() { performMemoryTrim(); });
	}
	g_trimTimer->start(1800);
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
// HyprlandFocusGrab (Real Win32 WH_MOUSE_LL + WH_KEYBOARD_LL outside-click & Escape dismissal)
// ============================================================================
#ifdef _WIN32
namespace {

QList<HyprlandFocusGrab*> g_activeGrabs;
HHOOK g_mouseHook = nullptr;
HHOOK g_keyHook = nullptr;

LRESULT CALLBACK focusGrabMouseProc(int nCode, WPARAM wParam, LPARAM lParam) {
	if (nCode == HC_ACTION
	    && (wParam == WM_LBUTTONDOWN || wParam == WM_RBUTTONDOWN || wParam == WM_MBUTTONDOWN)) {
		const auto* ms = reinterpret_cast<const MSLLHOOKSTRUCT*>(lParam);
		if (ms && !g_activeGrabs.isEmpty()) {
			const auto grabs = g_activeGrabs;
			for (auto* g : grabs) {
				if (g && g->active() && !g->containsGlobalScreenPoint(ms->pt.x, ms->pt.y)) {
					QMetaObject::invokeMethod(g, "dismissFromHook", Qt::QueuedConnection);
				}
			}
		}
	}
	return CallNextHookEx(g_mouseHook, nCode, wParam, lParam);
}

LRESULT CALLBACK focusGrabKeyProc(int nCode, WPARAM wParam, LPARAM lParam) {
	if (nCode == HC_ACTION && (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN)) {
		const auto* kb = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam);
		if (kb && kb->vkCode == VK_ESCAPE && !g_activeGrabs.isEmpty()) {
			const auto grabs = g_activeGrabs;
			for (auto* g : grabs) {
				if (g && g->active()) {
					// If the popup doesn't hold Win32 focus, dismiss immediately; if it does hold focus,
					// let QML's own Escape handler run first and dismiss 60ms later only if still open!
					if (!g->hasForegroundWindow()) {
						QMetaObject::invokeMethod(g, "dismissFromHook", Qt::QueuedConnection);
					} else {
						QTimer::singleShot(60, g, [g]() {
							if (g->active()) g->dismissFromHook();
						});
					}
				}
			}
		}
	}
	return CallNextHookEx(g_keyHook, nCode, wParam, lParam);
}

void syncFocusGrabHooks() {
	if (!g_activeGrabs.isEmpty()) {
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
		QTimer::singleShot(140, this, [this]() {
			if (m_active) m_armed = true;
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

void HyprlandFocusGrab::dismissFromHook() {
	if (!m_active || !m_armed) return;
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
// ============================================================================
ScreencopyView::ScreencopyView(QQuickItem* parent) : QQuickPaintedItem(parent) {
	setRenderTarget(QQuickPaintedItem::FramebufferObject);
	setAntialiasing(true);
	connect(&m_timer, &QTimer::timeout, this, &ScreencopyView::captureFrame);
}

ScreencopyView::~ScreencopyView() {
	m_timer.stop();
}

void ScreencopyView::setCaptureSource(const QVariant& s) {
	m_src = s;
	emit changed();
	if (isVisible()) {
		QTimer::singleShot(0, this, &ScreencopyView::captureFrame);
	}
	updateCaptureTimer();
}

void ScreencopyView::setLive(bool v) {
	if (m_live == v) return;
	m_live = v;
	emit changed();
	updateCaptureTimer();
	if (v && isVisible()) {
		QTimer::singleShot(0, this, &ScreencopyView::captureFrame);
	}
}

void ScreencopyView::itemChange(ItemChange change, const ItemChangeData& value) {
	QQuickPaintedItem::itemChange(change, value);
	if (change == ItemVisibleHasChanged) {
		if (!value.boolValue) {
			m_timer.stop();
			if (!m_frame.isNull()) {
				m_frame = QImage();
				emit changed();
			}
		} else {
			QTimer::singleShot(0, this, &ScreencopyView::captureFrame);
			updateCaptureTimer();
		}
	}
}

void ScreencopyView::updateCaptureTimer() {
	if (m_live && isVisible() && m_src.isValid()) {
		if (!m_timer.isActive()) m_timer.start(500);
	} else {
		m_timer.stop();
	}
}

void ScreencopyView::captureFrame() {
#ifdef _WIN32
	if (!isVisible()) return;
	auto* top = qobject_cast<HyprToplevel*>(m_src.value<QObject*>());
	if (!top) return;
	bool ok = false;
	const qulonglong rawH = top->address().toULongLong(&ok, 16);
	if (!ok || !rawH) return;
	HWND hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(rawH));
	if (!IsWindow(hwnd) || IsIconic(hwnd)) return;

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
	if (bmp && bits) {
		HGDIOBJ old = SelectObject(memDc, bmp);
		// PW_RENDERFULLCONTENT (0x2) captures D3D11/Chromium/Electron/GPUI windows cleanly!
		captured = PrintWindow(hwnd, memDc, 0x00000002) != 0;
		if (!captured) captured = PrintWindow(hwnd, memDc, 0) != 0;
		if (captured) {
			QImage full(reinterpret_cast<const uchar*>(bits), srcW, srcH, srcW * 4, QImage::Format_ARGB32);
			// Downscale immediately to thumbnail resolution to keep GPU texture memory tiny (<360 KB)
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
		emit changed();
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
	QProcess p;
	p.setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments* ca) {
		ca->flags |= CREATE_NO_WINDOW;
	});
	p.start(QStringLiteral("powercfg.exe"), { QStringLiteral("/getactivescheme") });
	if (p.waitForFinished(800)) {
		const QString out = QString::fromUtf8(p.readAllStandardOutput()).toLower();
		if (out.contains(QStringLiteral("a1841308")) || out.contains(QStringLiteral("saver"))) {
			m_profile = PowerProfile::PowerSaver;
		} else if (out.contains(QStringLiteral("8c5e7fda")) || out.contains(QStringLiteral("high performance")) || out.contains(QStringLiteral("ultimate"))) {
			m_profile = PowerProfile::Performance;
		} else {
			m_profile = PowerProfile::Balanced;
		}
	}
#endif
}

void PowerProfilesSingleton::setProfile(int p) {
	if (m_profile == p) return;
	m_profile = p;
	emit profileChanged();
#ifdef _WIN32
	QString guid = QStringLiteral("381b4222-f694-41f0-9685-ff5bb260df2e"); // Balanced
	if (p == PowerProfile::PowerSaver) guid = QStringLiteral("a1841308-3541-4fab-bc81-f71556f20b4a");
	else if (p == PowerProfile::Performance) guid = QStringLiteral("8c5e7fda-e8bf-4a96-9a85-a6e23a8c635c");
	startDetachedNoWindow(QStringLiteral("powercfg.exe"), { QStringLiteral("/setactive"), guid });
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
	setFlags(Qt::FramelessWindowHint | Qt::Tool | Qt::WindowStaysOnTopHint | Qt::WindowDoesNotAcceptFocus);
	setColor(Qt::transparent);
	// Release D3D11 swapchains & textures immediately when hidden overlays close
	setPersistentSceneGraph(false);
	setPersistentGraphics(false);
	connect(m_anchors, &QsAnchors::changed, this, &PanelWindow::syncGeometry);
	connect(m_margins, &QsMargins::changed, this, &PanelWindow::syncGeometry);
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
		if (isVisible()) syncGeometry();
	}
}

void PanelWindow::setExclusiveZone(int z) {
	if (m_exclusiveZone != z) {
		m_exclusiveZone = z;
		emit layoutChanged();
		if (isVisible()) syncGeometry();
	}
}

void PanelWindow::setExclusionMode(int m) {
	if (m_exclusionMode != m) {
		m_exclusionMode = m;
		emit layoutChanged();
		if (isVisible()) syncGeometry();
	}
}

void PanelWindow::setAboveWindows(bool v) {
	if (m_aboveWindows != v) {
		m_aboveWindows = v;
		emit layoutChanged();
		if (isVisible()) applyWin32PanelFlags();
	}
}

void PanelWindow::setFocusable(bool v) {
	if (m_focusable != v) {
		m_focusable = v;
		Qt::WindowFlags fl = Qt::FramelessWindowHint | Qt::Tool | Qt::WindowStaysOnTopHint;
		if (!m_focusable) fl |= Qt::WindowDoesNotAcceptFocus;
		setFlags(fl);
		emit layoutChanged();
		if (isVisible()) applyWin32PanelFlags();
	}
}

void PanelWindow::setImplicitWidth(int w) {
	if (m_implicitWidth != w) {
		m_implicitWidth = w;
		emit layoutChanged();
		if (isVisible()) syncGeometry();
	}
}

void PanelWindow::setImplicitHeight(int h) {
	if (m_implicitHeight != h) {
		m_implicitHeight = h;
		emit layoutChanged();
		if (isVisible()) syncGeometry();
	}
}

void PanelWindow::setLayerNamespace(const QString& ns) {
	if (m_layerNs != ns) {
		m_layerNs = ns;
		if (isVisible()) applyWin32PanelFlags();
	}
}

void PanelWindow::syncGeometry() {
	// Never allocate a native HWND / D3D11 surface for hidden overlays!
	if (!isVisible()) return;
	QScreen* sc = (m_qsScreen && m_qsScreen->raw()) ? m_qsScreen->raw() : QGuiApplication::primaryScreen();
	if (!sc) return;
	QRect sg = sc->geometry();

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
	applyWin32PanelFlags();
	registerAppBarIfNeeded(target);
}

void PanelWindow::showEvent(QShowEvent* ev) {
	QQuickWindow::showEvent(ev);
	syncGeometry();
}

void PanelWindow::hideEvent(QHideEvent* ev) {
	unregisterAppBar();
	QQuickWindow::hideEvent(ev);
	scheduleIdleTrim();
}

void PanelWindow::applyWin32PanelFlags() {
#ifdef _WIN32
	HWND hwnd = reinterpret_cast<HWND>(winId());
	if (!hwnd) return;
	const bool isBackdrop = (m_layerNs == QStringLiteral("obuntu-panel-backdrop"));
	LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
	ex |= WS_EX_TOOLWINDOW;
	if (m_aboveWindows && !isBackdrop) {
		ex |= WS_EX_TOPMOST;
	} else {
		ex &= ~WS_EX_TOPMOST;
	}
	if (isBackdrop) {
		// Real WH_MOUSE_LL in HyprlandFocusGrab handles all outside clicks natively; never let the transparent
		// backdrop sit on top of QuickPanel or swallow clicks!
		ex |= WS_EX_NOACTIVATE | WS_EX_TRANSPARENT;
	} else {
		ex &= ~WS_EX_TRANSPARENT;
		if (!m_focusable) ex |= WS_EX_NOACTIVATE;
		else ex &= ~WS_EX_NOACTIVATE;
	}
	SetWindowLongPtrW(hwnd, GWL_EXSTYLE, ex);
	UINT swpFlags = SWP_NOMOVE | SWP_NOSIZE | SWP_FRAMECHANGED;
	if (!m_focusable || isBackdrop) swpFlags |= SWP_NOACTIVATE;
	HWND insertAfter = (!m_aboveWindows || isBackdrop) ? HWND_BOTTOM : HWND_TOPMOST;
	SetWindowPos(hwnd, insertAfter, 0, 0, 0, 0, swpFlags);
	if (m_focusable && !isBackdrop && isVisible()) {
		forceWin32Foreground(hwnd);
		requestActivate();
	}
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
// PopupWindow (Non-focus-stealing tooltips/previews + screen-clamped positioning)
// ============================================================================
PopupWindow::PopupWindow(QWindow* parent)
	: QQuickWindow(parent), m_anchor(new QsPopupAnchor(this)) {
	setFlags(Qt::FramelessWindowHint | Qt::Tool | Qt::WindowStaysOnTopHint | Qt::WindowDoesNotAcceptFocus);
	setColor(Qt::transparent);
	setPersistentSceneGraph(false);
	setPersistentGraphics(false);
	connect(m_anchor, &QsPopupAnchor::changed, this, &PopupWindow::reposition);
}

void PopupWindow::setGrabFocus(bool g) {
	if (m_grabFocus == g) return;
	m_grabFocus = g;
	Qt::WindowFlags fl = Qt::FramelessWindowHint | Qt::Tool | Qt::WindowStaysOnTopHint;
	if (!m_grabFocus) fl |= Qt::WindowDoesNotAcceptFocus;
	setFlags(fl);
	emit layoutChanged();
}

QQmlListProperty<QObject> PopupWindow::data() {
	return QQmlListProperty<QObject>(this, &m_nonVisual, &appendWindowChild, &countObjects, &atObject, &clearObjects);
}

void PopupWindow::setImplicitWidth(int w) {
	m_implicitWidth = qMax(1, w);
	if (isVisible()) reposition();
	emit layoutChanged();
}

void PopupWindow::setImplicitHeight(int h) {
	m_implicitHeight = qMax(1, h);
	if (isVisible()) reposition();
	emit layoutChanged();
}

void PopupWindow::reposition() {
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
	if (sc) {
		const QRect sg = sc->geometry();
		x = qBound(sg.left() + 6, x, qMax(sg.left() + 6, sg.right() - w - 5));
		y = qBound(sg.top() + 4, y, qMax(sg.top() + 4, sg.bottom() - h - 5));
	}
	setGeometry(x, y, w, h);
#ifdef _WIN32
	HWND hwnd = reinterpret_cast<HWND>(winId());
	if (hwnd) {
		LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
		ex |= WS_EX_TOOLWINDOW | WS_EX_TOPMOST;
		if (!m_grabFocus) ex |= WS_EX_NOACTIVATE;
		else ex &= ~WS_EX_NOACTIVATE;
		SetWindowLongPtrW(hwnd, GWL_EXSTYLE, ex);
		SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0,
		             SWP_NOMOVE | SWP_NOSIZE | SWP_FRAMECHANGED | (m_grabFocus ? 0 : SWP_NOACTIVATE));
		if (m_grabFocus) {
			forceWin32Foreground(hwnd);
			requestActivate();
		}
	}
#endif
}

void PopupWindow::showEvent(QShowEvent* ev) {
	QQuickWindow::showEvent(ev);
	reposition();
}

void PopupWindow::hideEvent(QHideEvent* ev) {
	QQuickWindow::hideEvent(ev);
	scheduleIdleTrim();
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
	const QString first = m_command.first();
	const QString joined = m_command.join(QLatin1Char(' '));

	// 0. In-process `qs -p ... ipc call ...` (0 ms, zero subprocess)
	if (tryHandleInProcessIpcCommand(first, m_command.mid(1))) {
		finishBuiltinImmediate(QByteArray());
		return true;
	}

	// 1. Native in-process TopBar live CPU/RAM streamer (barstat.py)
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
		emitBarstatSample();
		QTimer::singleShot(350, this, [this]() {
			if (m_running && m_builtinTimer) emitBarstatSample();
		});
		return true;
	}

	// 2. Native in-process FocusGuard lock-screen watcher (`obuntu-lockwatch` — eliminates 5s failing subprocess!)
	if (first == QStringLiteral("obuntu-lockwatch")) {
		m_prevLocked = isWindowsSessionLocked();
		m_builtinTimer = new QTimer(this);
		connect(m_builtinTimer, &QTimer::timeout, this, [this]() {
			const bool nowLocked = isWindowsSessionLocked();
			if (nowLocked != m_prevLocked) {
				m_prevLocked = nowLocked;
				emitStdoutBytes(nowLocked ? QByteArray("locked\n") : QByteArray("unlocked\n"), false);
			}
		});
		m_builtinTimer->start(3000);
		emit started();
		return true;
	}

	// 3. Native in-process AI usage bar poll (`obuntu-ai-usage bar --json` — eliminates 15s subprocess!)
	if (first == QStringLiteral("obuntu-ai-usage")) {
		QByteArray out("{\"show\":false}\n");
		QFile f(obuntuRootDir() + QStringLiteral("\\ai\\usage-bar.json"));
		if (f.open(QIODevice::ReadOnly)) {
			const QByteArray raw = f.readAll().trimmed();
			if (!raw.isEmpty()) out = raw + "\n";
		}
		finishBuiltinImmediate(out);
		return true;
	}

	// 4. Native in-process NotifyCenter polls (`obuntu-notify-ctl dnd status` / `history --json` — eliminates 20s subprocess!)
	if (first == QStringLiteral("obuntu-notify-ctl") && m_command.size() >= 2
	    && ((m_command[1] == QStringLiteral("dnd") && m_command.value(2) == QStringLiteral("status"))
	        || m_command[1] == QStringLiteral("history"))) {
		QFile f(obuntuRootDir() + QStringLiteral("\\state\\notify.json"));
		QJsonObject doc;
		if (f.open(QIODevice::ReadOnly)) {
			doc = QJsonDocument::fromJson(f.readAll()).object();
		}
		if (m_command[1] == QStringLiteral("dnd")) {
			const bool dnd = doc.value(QStringLiteral("dnd")).toBool(false);
			finishBuiltinImmediate(dnd ? QByteArray("on\n") : QByteArray("off\n"));
		} else {
			const QJsonArray items = doc.value(QStringLiteral("items")).toArray();
			finishBuiltinImmediate(QJsonDocument(items).toJson(QJsonDocument::Compact) + "\n");
		}
		return true;
	}

	// 5. Native in-process TopBar status poll (vol|net|bat|dic|ail|awk_lbl|ts|vpn|bat_st) & battery monitor
	if ((first == QStringLiteral("bash") || first == QStringLiteral("sh"))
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
				const QString aiActivePath = obuntuRootDir() + QStringLiteral("\\ai\\active.json");
				const QString ail = QFileInfo::exists(aiActivePath) ? QStringLiteral("1") : QStringLiteral("0");
				QString awkLbl;
				QFile af(obuntuRootDir() + QStringLiteral("\\state\\awake.active"));
				if (af.open(QIODevice::ReadOnly)) awkLbl = QString::fromUtf8(af.readLine()).trimmed();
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

	// 8. Native in-process `hyprctl -j clients` (MenuOverlay open windows list)
	if (joined.contains(QStringLiteral("hyprctl -j clients"))) {
		const QByteArray clients = g_hyprInstance ? g_hyprInstance->buildClientsJson() : QByteArray("[]\n");
		finishBuiltinImmediate(clients);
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
		finishBuiltinImmediate(QByteArray());
		return true;
	}

	// 15. Direct shell snippets (Lock, Suspend, Reboot, Poweroff, AI Usage trigger)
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

// ============================================================================
// FileView (With transparent Linux -> Windows path translation + setText)
// ============================================================================
FileView::FileView(QObject* parent) : QObject(parent) {
	connect(&m_watcher, &QFileSystemWatcher::fileChanged, this, [this]() {
		attachWatch();
		emit fileChanged();
	});
}

QString FileView::resolvedPath() const {
	return translateLinuxPath(m_path);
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
	const QString rp = resolvedPath();
	if (m_watch && !rp.isEmpty() && QFileInfo::exists(rp)) {
		m_watcher.addPath(rp);
	}
}

void FileView::reload() {
	const QString rp = resolvedPath();
	if (rp.isEmpty()) return;
	QFile f(rp);
	if (!f.open(QIODevice::ReadOnly)) {
		emit loadFailed(1);
		return;
	}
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

	if (tryHandleInProcessIpcCommand(list.first(), list.mid(1))) return;
	if ((list.first() == QStringLiteral("bash") || list.first() == QStringLiteral("sh"))
	    && list.size() >= 3 && tryHandleDirectShellSnippet(list[2])) {
		return;
	}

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
	m_ipc.insert(QStringLiteral("address"), QStringLiteral("0x") + addr);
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

	connect(&m_poll, &QTimer::timeout, this, &HyprlandSingleton::pollWm);
	m_poll.start(750);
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

void HyprlandSingleton::pollWm() {
	QByteArray raw = sendPipeRaw(R"({"cmd":"get_state"})");
	if (raw.isEmpty() || raw == m_lastRawState) {
		return;
	}
	m_lastRawState = raw;
	auto doc = QJsonDocument::fromJson(raw);
	QJsonObject st = doc.isObject() ? doc.object().value(QStringLiteral("state")).toObject() : QJsonObject{};
	if (st.isEmpty()) return;

	const int activeWs = st.value(QStringLiteral("active_workspace")).toInt(1);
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
		bool minimized = w.value(QStringLiteral("minimized")).toBool(false);
		HyprWorkspace* wsPtr = minimized
			? m_minimizedWs
			: ((wsId >= 1 && wsId <= m_wsList.size()) ? m_wsList[wsId - 1] : m_focusedWs);
		auto* top = new HyprToplevel(addr, title, appId, focused, wsPtr, this);
		m_ownedTops.append(top);
		allTops.append(QVariant::fromValue(top));
		if (!minimized) perWs[wsId].append(QVariant::fromValue(top));
		if (focused) m_activeTop = top;
	}
	for (auto* ws : m_wsList) {
		ws->toplevels()->setValues(perWs.value(ws->id()));
	}
	m_toplevels->setValues(allTops);
	emit stateChanged();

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
void HyprlandSingleton::refreshToplevels() { pollWm(); }

// ============================================================================
// DesktopEntriesSingleton (Real Windows Start Menu .lnk + Obuntu Apps)
// ============================================================================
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
	  m_command({ launchTarget }) {}

void DesktopEntry::execute() const {
	if (m_target.isEmpty()) return;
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
	std::wstring wtarget = m_target.toStdWString();
	ShellExecuteW(nullptr, L"open", wtarget.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
#endif
}

DesktopEntriesSingleton::DesktopEntriesSingleton(QObject* parent)
	: QObject(parent), m_apps(new ObjectModel(this)) {
	scanWindowsApps();
}

void DesktopEntriesSingleton::scanWindowsApps() {
	QSet<QString> seenNames;
	QVariantList vals;

	auto addEntry = [&](const QString& id, const QString& name, const QString& target,
	                    const QStringList& cats, const QString& cls, const QString& comment = QString()) {
		const QString key = name.toLower();
		if (seenNames.contains(key)) return;
		seenNames.insert(key);
		auto* e = new DesktopEntry(id, name, target, cats, cls, comment, QString(), this);
		m_entries.append(e);
		vals.append(QVariant::fromValue(e));
	};

	// Core Obuntu native apps always indexed first
	addEntry(QStringLiteral("obuntu-terminal"), QStringLiteral("Terminal"), QStringLiteral("obuntu-launch terminal"), { QStringLiteral("System") }, QStringLiteral("WindowsTerminal"), QStringLiteral("Obuntu Terminal"));
	addEntry(QStringLiteral("flea"), QStringLiteral("Files (Flea)"), QStringLiteral("obuntu-launch files"), { QStringLiteral("System") }, QStringLiteral("flea-gui"), QStringLiteral("GPUI Native File Manager"));
	addEntry(QStringLiteral("zen"), QStringLiteral("Browser"), QStringLiteral("obuntu-launch browser"), { QStringLiteral("Network") }, QStringLiteral("zen"), QStringLiteral("Preferred Web Browser"));
	addEntry(QStringLiteral("obuntu-security"), QStringLiteral("Security Center"), QStringLiteral("obuntu-security center open overview"), { QStringLiteral("Settings") }, QStringLiteral("quickshell"), QStringLiteral("Obuntu CE+ Security & Privacy"));
	addEntry(QStringLiteral("obuntu-ai"), QStringLiteral("Obuntu AI Hub"), QStringLiteral("obuntu-ai panel"), { QStringLiteral("Development") }, QStringLiteral("dev.obuntu.ai"), QStringLiteral("AI Providers, Models & Routing"));
	addEntry(QStringLiteral("obuntu-monitor"), QStringLiteral("System Monitor"), QStringLiteral("obuntu-launch terminal --float btop"), { QStringLiteral("System") }, QStringLiteral("btop4win"), QStringLiteral("CPU, Memory & Processes"));

	// Scan Windows Start Menu shortcuts (.lnk)
	const QStringList roots = {
		qEnvironmentVariable("ProgramData") + QStringLiteral("\\Microsoft\\Windows\\Start Menu\\Programs"),
		qEnvironmentVariable("APPDATA") + QStringLiteral("\\Microsoft\\Windows\\Start Menu\\Programs"),
	};
	for (const QString& root : roots) {
		if (!QDir(root).exists()) continue;
		QDirIterator it(root, { QStringLiteral("*.lnk") }, QDir::Files, QDirIterator::Subdirectories);
		while (it.hasNext() && m_entries.size() < 250) {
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
			id.replace(QRegularExpression(QStringLiteral("[^a-z0-9]+")), QStringLiteral("-"));
			addEntry(id, name, path, { cat }, id, fi.dir().dirName());
		}
	}
	m_apps->setValues(vals);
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
		if (e->name().toLower().contains(low) || e->id().toLower().contains(low)) {
			return QVariant::fromValue(e);
		}
	}
	return QVariant();
}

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
		if (sps.ACLineStatus == 1) {
			m_state = (sps.BatteryLifePercent >= 99) ? 4 : 1;
			m_timeToEmpty = 0;
			m_timeToFull = 0;
		} else {
			m_state = 2; // Discharging
			m_timeToEmpty = (sps.BatteryLifeTime != static_cast<DWORD>(-1)) ? static_cast<qint64>(sps.BatteryLifeTime) : 0;
			m_timeToFull = 0;
		}
		emit changed();
	}
#endif
}

UPowerSingleton::UPowerSingleton(QObject* parent) : QObject(parent), m_dev(new UPowerDevice(this)) {
	connect(&m_timer, &QTimer::timeout, m_dev, &UPowerDevice::refresh);
	m_timer.start(15000);
}

// ============================================================================
// PipewireSingleton (Real Win32 Core Audio WASAPI Sinks & Sources)
// ============================================================================
PwNodeAudio::PwNodeAudio(const QString& deviceId, bool isSink, QObject* parent)
	: QObject(parent), m_deviceId(deviceId), m_isSink(isSink) {
#ifdef _WIN32
	queryEndpointVolume(m_deviceId, m_isSink, m_volume, m_muted);
#endif
}

void PwNodeAudio::setVolume(qreal v) {
	const qreal clamped = qBound(0.0, v, 1.0);
	if (qAbs(m_volume - clamped) < 0.002) return;
	m_volume = clamped;
#ifdef _WIN32
	setEndpointVolume(m_deviceId, m_isSink, m_volume, true, m_muted, false);
#endif
	emit changed();
}

void PwNodeAudio::setMuted(bool m) {
	if (m_muted == m) return;
	m_muted = m;
#ifdef _WIN32
	setEndpointVolume(m_deviceId, m_isSink, m_volume, false, m_muted, true);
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

PwNode::PwNode(const QString& deviceId, const QString& friendlyName, bool isSink, QObject* parent)
	: QObject(parent),
	  m_deviceId(deviceId),
	  m_friendly(friendlyName),
	  m_isSink(isSink),
	  m_audio(new PwNodeAudio(deviceId, isSink, this)) {}

PipewireSingleton::PipewireSingleton(QObject* parent)
	: QObject(parent), m_nodes(new ObjectModel(this)) {
	refresh();
	connect(&m_refreshTimer, &QTimer::timeout, this, [this]() {
#ifdef _WIN32
		if (m_defaultSink && m_defaultSink->audio()) {
			qreal v = 0.5; bool m = false;
			if (queryEndpointVolume(m_defaultSink->name(), true, v, m)) {
				m_defaultSink->audio()->updateFromSystem(v, m);
			}
		}
		if (m_defaultSource && m_defaultSource->audio()) {
			qreal v = 0.5; bool m = false;
			if (queryEndpointVolume(m_defaultSource->name(), false, v, m)) {
				m_defaultSource->audio()->updateFromSystem(v, m);
			}
		}
#endif
	});
	m_refreshTimer.start(5000);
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
	m_defaultSink = node;
	emit defaultAudioSinkChanged();
}

void PipewireSingleton::setPreferredDefaultAudioSource(PwNode* node) {
	if (!node || node->isSink()) return;
	m_defaultSource = node;
	emit defaultAudioSourceChanged();
}

// ============================================================================
// BluetoothSingleton (Lazy Win32 bthprops.cpl Enumeration)
// ============================================================================
void BluetoothDevice::connect() {
#ifdef _WIN32
	ShellExecuteW(nullptr, L"open", L"ms-settings:bluetooth", nullptr, nullptr, SW_SHOWNORMAL);
#endif
}

void BluetoothDevice::disconnect() {
#ifdef _WIN32
	ShellExecuteW(nullptr, L"open", L"ms-settings:bluetooth", nullptr, nullptr, SW_SHOWNORMAL);
#endif
}

void BluetoothDevice::pair() {
#ifdef _WIN32
	ShellExecuteW(nullptr, L"open", L"ms-settings:bluetooth", nullptr, nullptr, SW_SHOWNORMAL);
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
	ShellExecuteW(nullptr, L"open", L"ms-settings:bluetooth", nullptr, nullptr, SW_SHOWNORMAL);
#endif
}

void BluetoothAdapter::setDiscovering(bool on) {
	m_discovering = on;
	emit changed();
	if (on) {
		refresh();
#ifdef _WIN32
		ShellExecuteW(nullptr, L"open", L"ms-settings:bluetooth", nullptr, nullptr, SW_SHOWNORMAL);
#endif
	}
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
					do {
						const QString name = QString::fromWCharArray(di.szName).trimmed();
						const QString addr = QString::number(di.Address.ullLong, 16);
						if (!name.isEmpty()) {
							auto* dev = new BluetoothDevice(name, addr, di.fAuthenticated || di.fRemembered, di.fConnected != FALSE, this);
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
	QString local = s;
	if (local.startsWith(QStringLiteral("file:///"))) local = QUrl(local).toLocalFile();
	else if (local.startsWith(QStringLiteral("file://"))) local = local.mid(7);
	local = translateLinuxPath(local);
	if (!local.isEmpty() && QFileInfo::exists(local)) {
		m_img.load(local);
	} else {
		m_img = QImage();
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

	qmlRegisterAnonymousType<ObjectModel>("Quickshell", 1);
	qmlRegisterAnonymousType<QsScreen>("Quickshell", 1);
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
