#pragma once

#include <QColor>
#include <QHash>
#include <QImage>
#include <QJsonObject>
#include <QLocalServer>
#include <QObject>
#include <QPointer>
#include <QProcess>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QQmlListProperty>
#include <QQmlParserStatus>
#include <QQuickImageProvider>
#include <QQuickItem>
#include <QQuickPaintedItem>
#include <QQuickWindow>
#include <QRectF>
#include <QScreen>
#include <QSize>
#include <QStringList>
#include <QTimer>
#include <QVariantList>
#include <QVariantMap>

namespace qswin {

// Must run before QGuiApplication exists (process-wide environment defaults).
void configureProcessEnvironment();
// `true` only for the always-running desktop shell (`shell.qml`): it alone consumes the WM's
// auto-reset push event, so a second quickshell.exe (Security Center, Setup) can never steal a wakeup.
void setDesktopShellMode(bool isDesktopShell);
void setActiveQmlEngine(QQmlEngine* engine);
void performMemoryTrim();
void scheduleIdleTrim();
QString translateLinuxPath(const QString& rawPath);
QImage extractWindowsIcon(const QString& targetPath, const QSize& requestedSize = QSize(64, 64));
void recordRunningProcessExe(const QString& appId, quint64 hwndVal);
QString lookupRunningProcessExe(const QString& appId);

class WinIconImageProvider : public QQuickImageProvider {
public:
	WinIconImageProvider()
		: QQuickImageProvider(QQuickImageProvider::Image, QQmlImageProviderBase::ForceAsynchronousImageLoading) {}
	QImage requestImage(const QString& id, QSize* size, const QSize& requestedSize) override;
};

// ============================================================================
// Common ObjectModel wrapper (`{ values: [...] }`) matching upstream Quickshell
// ============================================================================
class ObjectModel : public QObject {
	Q_OBJECT
	Q_PROPERTY(QVariantList values READ values NOTIFY valuesChanged)
public:
	explicit ObjectModel(QObject* parent = nullptr) : QObject(parent) {}
	QVariantList values() const { return m_values; }
	void setValues(const QVariantList& v) {
		m_values = v;
		m_objs.clear();
		m_objsValid = false;
		emit valuesChanged();
	}
	// Same objects in the same order as last time: nothing to tell QML (returns false).
	// Upstream Quickshell models behave the same way: `values` only changes when membership or order does.
	bool setObjects(const QList<QObject*>& objs) {
		if (m_objsValid && objs == m_objs) return false;
		m_objsValid = true;
		m_objs = objs;
		QVariantList v;
		v.reserve(objs.size());
		for (QObject* o : objs) v.append(QVariant::fromValue(o));
		m_values = v;
		emit valuesChanged();
		return true;
	}
signals:
	void valuesChanged();
private:
	QVariantList m_values;
	QList<QObject*> m_objs;
	bool m_objsValid = false;
};

// ============================================================================
// SysEvents: one process-wide hub that turns OS notifications into Qt signals so nothing has to poll.
//   - session lock:   WTSRegisterSessionNotification + EVENT_SYSTEM_DESKTOPSWITCH (hints only; the answer
//                     always comes from isWindowsSessionLocked(), exactly like the old 6 s poll)
//   - display on/off, AC/battery: PowerSettingRegisterNotification (kernel callback, not a window message)
//   - work area:      WM_SETTINGCHANGE / WM_DISPLAYCHANGE (hints only; the work area is re-read)
//   - heartbeat():    the single slow safety tick every periodic safety net shares (one wakeup, not five)
// Window messages can be posted by any same-user process, so no handler trusts their parameters.
// ============================================================================
class SysEvents : public QObject {
	Q_OBJECT
public:
	static SysEvents* instance();
	~SysEvents() override;
	bool sessionLocked() const { return m_locked; }
	bool displayOn() const { return m_displayOn; }
	// Someone can see the desktop: display on and session unlocked. Sampling pauses while this is false.
	bool userPresent() const { return m_displayOn && !m_locked; }
	static constexpr int kHeartbeatMs = 15000;
	// Internal: entry points for the Win32 callbacks (GUI thread).
	void onNativeMessage(quint32 msg, quint64 wParam);
	void onDesktopSwitch();
	void onPowerSetting(int which, quint32 value);
	void onResume();
signals:
	void sessionLockedChanged(bool locked);
	void displayOnChanged(bool on);
	void userPresentChanged(bool present);
	void powerStatusChanged();
	void workAreaMaybeChanged();
	void heartbeat();
private:
	explicit SysEvents(QObject* parent = nullptr);
	void recheckLock();
	void settleLockRechecks();
	void tryRegisterSessionNotifications();
	void unregisterOsCallbacks();
	void setPresenceInputs(bool locked, bool displayOn);
	bool effectiveDisplayOn() const;
	QTimer m_heartbeat;
	QTimer m_lockFallback;
	QTimer m_settle;
	QTimer m_workAreaDebounce;
	int m_settleStep = 0;
	bool m_locked = false;
	bool m_displayOn = true;
	bool m_wtsRegistered = false;
	bool m_desktopHook = false;
	// Raw display inputs: this session's display (-1 = never reported) and the physical console's.
	int m_sessionDisplay = -1;
	bool m_consoleDisplayOn = true;
	void* m_hwnd = nullptr;
	void* m_winEventHook = nullptr;
	void* m_powerHandles[4] = { nullptr, nullptr, nullptr, nullptr };
	void* m_suspendHandle = nullptr;
};

// ============================================================================
// Screen wrapper (`Quickshell.screens`)
// ============================================================================
class QsScreen : public QObject {
	Q_OBJECT
	Q_PROPERTY(QString name READ name CONSTANT)
	Q_PROPERTY(int width READ width NOTIFY geometryChanged)
	Q_PROPERTY(int height READ height NOTIFY geometryChanged)
	Q_PROPERTY(qreal devicePixelRatio READ devicePixelRatio NOTIFY geometryChanged)
public:
	explicit QsScreen(QScreen* s, QObject* parent = nullptr);
	QScreen* raw() const { return m_screen.data(); }
	QString name() const { return m_screen ? m_screen->name() : QStringLiteral("DISPLAY1"); }
	int width() const { return m_screen ? m_screen->geometry().width() : 1920; }
	int height() const { return m_screen ? m_screen->geometry().height() : 1080; }
	qreal devicePixelRatio() const { return m_screen ? m_screen->devicePixelRatio() : 1.0; }
signals:
	void geometryChanged();
private:
	// QPointer: Windows deletes the QScreen when a monitor sleeps or is unplugged, while bindings still hold the wrapper.
	QPointer<QScreen> m_screen;
};

// ============================================================================
// Quickshell core containers: ShellRoot, Scope, Singleton, Variants, LazyLoader, Region
// ============================================================================
class ShellRoot : public QObject {
	Q_OBJECT
	Q_CLASSINFO("DefaultProperty", "data")
	Q_PROPERTY(QQmlListProperty<QObject> data READ data)
public:
	explicit ShellRoot(QObject* parent = nullptr) : QObject(parent) {}
	QQmlListProperty<QObject> data();
private:
	QList<QObject*> m_children;
};

class Scope : public QObject {
	Q_OBJECT
	Q_CLASSINFO("DefaultProperty", "data")
	Q_PROPERTY(QQmlListProperty<QObject> data READ data)
public:
	explicit Scope(QObject* parent = nullptr) : QObject(parent) {}
	QQmlListProperty<QObject> data();
private:
	QList<QObject*> m_children;
};

class Singleton : public QObject {
	Q_OBJECT
	Q_CLASSINFO("DefaultProperty", "data")
	Q_PROPERTY(QQmlListProperty<QObject> data READ data)
public:
	explicit Singleton(QObject* parent = nullptr) : QObject(parent) {}
	QQmlListProperty<QObject> data();
private:
	QList<QObject*> m_children;
};

class QsRegion : public QObject {
	Q_OBJECT
	Q_CLASSINFO("DefaultProperty", "regions")
	Q_PROPERTY(QQuickItem* item READ item WRITE setItem NOTIFY itemChanged)
	Q_PROPERTY(int intersection READ intersection WRITE setIntersection NOTIFY intersectionChanged)
	Q_PROPERTY(QQmlListProperty<QObject> regions READ regions)
public:
	explicit QsRegion(QObject* parent = nullptr) : QObject(parent) {}
	QQuickItem* item() const { return m_item; }
	void setItem(QQuickItem* i) { if (m_item != i) { m_item = i; emit itemChanged(); } }
	int intersection() const { return m_intersection; }
	void setIntersection(int v) { if (m_intersection != v) { m_intersection = v; emit intersectionChanged(); } }
	QQmlListProperty<QObject> regions();
	bool isEmptyMask() const;
	bool containsScenePoint(const QPointF& pt) const;
	void connectChangeSignals(QObject* receiver, const char* slot) const;
signals:
	void itemChanged();
	void intersectionChanged();
private:
	QQuickItem* m_item = nullptr;
	int m_intersection = 0;
	QList<QObject*> m_regions;
};

class Variants : public QObject, public QQmlParserStatus {
	Q_OBJECT
	Q_INTERFACES(QQmlParserStatus)
	Q_CLASSINFO("DefaultProperty", "delegate")
	Q_PROPERTY(QVariant model READ model WRITE setModel NOTIFY modelChanged)
	Q_PROPERTY(QQmlComponent* delegate READ delegate WRITE setDelegate NOTIFY delegateChanged)
	Q_PROPERTY(QVariantList instances READ instances NOTIFY instancesChanged)
public:
	explicit Variants(QObject* parent = nullptr) : QObject(parent) {}
	QVariant model() const { return m_model; }
	void setModel(const QVariant& m);
	QQmlComponent* delegate() const { return m_delegate; }
	void setDelegate(QQmlComponent* d);
	QVariantList instances() const { return m_instances; }
	void classBegin() override {}
	void componentComplete() override;
signals:
	void modelChanged();
	void delegateChanged();
	void instancesChanged();
private:
	void rebuild(bool discardAll = false);
	QVariant m_model;
	QQmlComponent* m_delegate = nullptr;
	QVariantList m_instances;
	QList<QObject*> m_owned;
	// Parallel to m_owned: the model value and the context each instance was built for.
	QVariantList m_keys;
	QList<QQmlContext*> m_ctxs;
	bool m_complete = false;
};

class LazyLoader : public QObject, public QQmlParserStatus {
	Q_OBJECT
	Q_INTERFACES(QQmlParserStatus)
	Q_CLASSINFO("DefaultProperty", "component")
	Q_PROPERTY(QUrl source READ source WRITE setSource NOTIFY sourceChanged)
	Q_PROPERTY(QQmlComponent* component READ component WRITE setComponent NOTIFY componentChanged)
	Q_PROPERTY(bool active READ active WRITE setActive NOTIFY activeChanged)
	Q_PROPERTY(bool loading READ loading WRITE setLoading NOTIFY loadingChanged)
	Q_PROPERTY(QObject* item READ item NOTIFY itemChanged)
public:
	explicit LazyLoader(QObject* parent = nullptr) : QObject(parent) {}
	QUrl source() const { return m_source; }
	void setSource(const QUrl& s);
	QQmlComponent* component() const { return m_component; }
	void setComponent(QQmlComponent* c);
	bool active() const { return m_active; }
	void setActive(bool a);
	bool loading() const { return m_loading; }
	void setLoading(bool l);
	QObject* item() const { return m_item; }
	void classBegin() override {}
	void componentComplete() override;
signals:
	void sourceChanged();
	void componentChanged();
	void activeChanged();
	void loadingChanged();
	void itemChanged();
private:
	void loadNow();
	QUrl m_source;
	QQmlComponent* m_component = nullptr;
	bool m_active = false;
	bool m_loading = false;
	QObject* m_item = nullptr;
	bool m_complete = false;
};

// ============================================================================
// Anchors, Margins, PopupAnchor & WlrLayershell attached properties
// ============================================================================
class QsAnchors : public QObject {
	Q_OBJECT
	Q_PROPERTY(bool top READ top WRITE setTop NOTIFY changed)
	Q_PROPERTY(bool bottom READ bottom WRITE setBottom NOTIFY changed)
	Q_PROPERTY(bool left READ left WRITE setLeft NOTIFY changed)
	Q_PROPERTY(bool right READ right WRITE setRight NOTIFY changed)
public:
	explicit QsAnchors(QObject* parent = nullptr) : QObject(parent) {}
	bool top() const { return m_top; }
	void setTop(bool v) { if (m_top != v) { m_top = v; emit changed(); } }
	bool bottom() const { return m_bottom; }
	void setBottom(bool v) { if (m_bottom != v) { m_bottom = v; emit changed(); } }
	bool left() const { return m_left; }
	void setLeft(bool v) { if (m_left != v) { m_left = v; emit changed(); } }
	bool right() const { return m_right; }
	void setRight(bool v) { if (m_right != v) { m_right = v; emit changed(); } }
signals:
	void changed();
private:
	bool m_top = false, m_bottom = false, m_left = false, m_right = false;
};

class QsMargins : public QObject {
	Q_OBJECT
	Q_PROPERTY(int top READ top WRITE setTop NOTIFY changed)
	Q_PROPERTY(int bottom READ bottom WRITE setBottom NOTIFY changed)
	Q_PROPERTY(int left READ left WRITE setLeft NOTIFY changed)
	Q_PROPERTY(int right READ right WRITE setRight NOTIFY changed)
public:
	explicit QsMargins(QObject* parent = nullptr) : QObject(parent) {}
	int top() const { return m_top; }
	void setTop(int v) { if (m_top != v) { m_top = v; emit changed(); } }
	int bottom() const { return m_bottom; }
	void setBottom(int v) { if (m_bottom != v) { m_bottom = v; emit changed(); } }
	int left() const { return m_left; }
	void setLeft(int v) { if (m_left != v) { m_left = v; emit changed(); } }
	int right() const { return m_right; }
	void setRight(int v) { if (m_right != v) { m_right = v; emit changed(); } }
signals:
	void changed();
private:
	int m_top = 0, m_bottom = 0, m_left = 0, m_right = 0;
};

class WlrLayer : public QObject {
	Q_OBJECT
public:
	enum Value { Background = 0, Bottom = 1, Top = 2, Overlay = 3 };
	Q_ENUM(Value)
};

class WlrKeyboardFocus : public QObject {
	Q_OBJECT
public:
	enum Value { None = 0, Exclusive = 1, OnDemand = 2 };
	Q_ENUM(Value)
};

class ExclusionMode : public QObject {
	Q_OBJECT
public:
	enum Value { Normal = 0, Ignore = 1, Auto = 2 };
	Q_ENUM(Value)
};

class PopupAdjustment : public QObject {
	Q_OBJECT
public:
	enum Value {
		None = 0, FlipX = 1, FlipY = 2, Flip = 3,
		SlideX = 4, SlideY = 8, Slide = 12,
		ResizeX = 16, ResizeY = 32, Resize = 48, All = 63
	};
	Q_ENUM(Value)
};

class HyprlandFocusGrab : public QObject {
	Q_OBJECT
	Q_PROPERTY(QVariantList windows READ windows WRITE setWindows NOTIFY windowsChanged)
	Q_PROPERTY(bool active READ active WRITE setActive NOTIFY activeChanged)
public:
	explicit HyprlandFocusGrab(QObject* parent = nullptr);
	~HyprlandFocusGrab() override;
	QVariantList windows() const { return m_windows; }
	void setWindows(const QVariantList& w) { m_windows = w; emit windowsChanged(); }
	bool active() const { return m_active; }
	void setActive(bool a);
	bool containsGlobalScreenPoint(int sx, int sy) const;
	bool hasForegroundWindow() const;
	quint64 generation() const { return m_gen; }
	Q_INVOKABLE void dismissFromHook(quint64 expectedGen = 0);
signals:
	void windowsChanged();
	void activeChanged();
	void cleared();
private:
	void onAppStateOrFocusChanged();
	bool isAllowedWindow(QWindow* w) const;
	QVariantList m_windows;
	bool m_active = false;
	bool m_armed = false;
	quint64 m_gen = 0;
};

class ScreencopyView : public QQuickPaintedItem {
	Q_OBJECT
	Q_PROPERTY(QVariant captureSource READ captureSource WRITE setCaptureSource NOTIFY captureSourceChanged)
	Q_PROPERTY(bool live READ live WRITE setLive NOTIFY liveChanged)
	Q_PROPERTY(bool paintCursor READ paintCursor WRITE setPaintCursor NOTIFY paintCursorChanged)
	Q_PROPERTY(QSizeF constraintSize READ constraintSize WRITE setConstraintSize NOTIFY constraintSizeChanged)
	Q_PROPERTY(bool hasContent READ hasContent NOTIFY hasContentChanged)
	Q_PROPERTY(QSize sourceSize READ sourceSize NOTIFY sourceSizeChanged)
public:
	explicit ScreencopyView(QQuickItem* parent = nullptr);
	~ScreencopyView() override;
	QVariant captureSource() const { return m_src; }
	void setCaptureSource(const QVariant& s);
	bool live() const { return m_live; }
	void setLive(bool v);
	bool paintCursor() const { return m_cursor; }
	void setPaintCursor(bool v) { if (m_cursor != v) { m_cursor = v; emit paintCursorChanged(); } }
	QSizeF constraintSize() const { return m_constraintSize; }
	void setConstraintSize(const QSizeF& sz) { if (m_constraintSize != sz) { m_constraintSize = sz; emit constraintSizeChanged(); } }
	bool hasContent() const { return !m_frame.isNull(); }
	QSize sourceSize() const { return m_sourceSize; }
	Q_INVOKABLE void captureFrame();
	void paint(QPainter* painter) override;
protected:
	void itemChange(ItemChange change, const ItemChangeData& value) override;
signals:
	void captureSourceChanged();
	void liveChanged();
	void paintCursorChanged();
	void constraintSizeChanged();
	void hasContentChanged();
	void sourceSizeChanged();
private:
	bool isCaptureEligible() const;
	void onWindowVisibleChanged();
	void updateCaptureTimer();
	QVariant m_src;
	QPointer<QObject> m_srcObj; // the toplevel behind m_src; cleared by Qt when the window closes
	QSizeF m_constraintSize;
	QImage m_frame;
	QSize m_sourceSize;
	QTimer m_timer;
	QMetaObject::Connection m_winVisConn;
	bool m_live = false;
	bool m_cursor = false;
};

class UPowerDeviceState : public QObject {
	Q_OBJECT
public:
	enum Value {
		Unknown = 0, Charging = 1, Discharging = 2, Empty = 3,
		FullyCharged = 4, PendingCharge = 5, PendingDischarge = 6
	};
	Q_ENUM(Value)
};

class PowerProfile : public QObject {
	Q_OBJECT
public:
	enum Value { PowerSaver = 0, Balanced = 1, Performance = 2 };
	Q_ENUM(Value)
};

class PowerProfilesSingleton : public QObject {
	Q_OBJECT
	Q_PROPERTY(int profile READ profile WRITE setProfile NOTIFY profileChanged)
	Q_PROPERTY(bool hasPerformanceProfile READ hasPerformanceProfile CONSTANT)
public:
	explicit PowerProfilesSingleton(QObject* parent = nullptr);
	int profile() const { return m_profile; }
	void setProfile(int p);
	bool hasPerformanceProfile() const { return true; }
signals:
	void profileChanged();
private:
	void refreshFromWindows();
	int m_profile = PowerProfile::Balanced;
};

class PanelWindow;

class WlrLayershellAttached : public QObject {
	Q_OBJECT
	Q_PROPERTY(int layer READ layer WRITE setLayer NOTIFY changed)
	Q_PROPERTY(int keyboardFocus READ keyboardFocus WRITE setKeyboardFocus NOTIFY changed)
	Q_PROPERTY(int exclusionMode READ exclusionMode WRITE setExclusionMode NOTIFY changed)
	Q_PROPERTY(QString namespace READ ns WRITE setNs NOTIFY changed)
public:
	explicit WlrLayershellAttached(QObject* parent = nullptr) : QObject(parent) {}
	int layer() const { return m_layer; }
	void setLayer(int v);
	int keyboardFocus() const { return m_kb; }
	void setKeyboardFocus(int v);
	int exclusionMode() const { return m_excl; }
	void setExclusionMode(int v);
	QString ns() const { return m_ns; }
	void setNs(const QString& v);
signals:
	void changed();
private:
	int m_layer = WlrLayer::Top;
	int m_kb = WlrKeyboardFocus::None;
	int m_excl = ExclusionMode::Normal;
	QString m_ns;
};

class WlrLayershell : public QObject {
	Q_OBJECT
public:
	static WlrLayershellAttached* qmlAttachedProperties(QObject* obj) {
		return new WlrLayershellAttached(obj);
	}
};

// ============================================================================
// Windows: PanelWindow, FloatingWindow, PopupWindow
// ============================================================================
class PanelWindow : public QQuickWindow {
	Q_OBJECT
	Q_CLASSINFO("DefaultProperty", "data")
	Q_PROPERTY(QQmlListProperty<QObject> data READ data)
	Q_PROPERTY(QsScreen* screen READ qsScreen WRITE setQsScreen NOTIFY qsScreenChanged)
	Q_PROPERTY(QsAnchors* anchors READ anchors CONSTANT)
	Q_PROPERTY(QsMargins* margins READ margins CONSTANT)
	Q_PROPERTY(int exclusiveZone READ exclusiveZone WRITE setExclusiveZone NOTIFY exclusiveZoneChanged)
	Q_PROPERTY(int exclusionMode READ exclusionMode WRITE setExclusionMode NOTIFY exclusionModeChanged)
	Q_PROPERTY(bool aboveWindows READ aboveWindows WRITE setAboveWindows NOTIFY aboveWindowsChanged)
	Q_PROPERTY(bool focusable READ focusable WRITE setFocusable NOTIFY focusableChanged)
	Q_PROPERTY(int implicitWidth READ implicitWidth WRITE setImplicitWidth NOTIFY implicitWidthChanged)
	Q_PROPERTY(int implicitHeight READ implicitHeight WRITE setImplicitHeight NOTIFY implicitHeightChanged)
	Q_PROPERTY(QsRegion* mask READ mask WRITE setMask NOTIFY maskChanged)
public:
	explicit PanelWindow(QWindow* parent = nullptr);
	~PanelWindow() override;
	QQmlListProperty<QObject> data();
	QsScreen* qsScreen() const { return m_qsScreen.data(); }
	void setQsScreen(QsScreen* s);
	QsAnchors* anchors() const { return m_anchors; }
	QsMargins* margins() const { return m_margins; }
	int exclusiveZone() const { return m_exclusiveZone; }
	void setExclusiveZone(int z);
	int exclusionMode() const { return m_exclusionMode; }
	void setExclusionMode(int m);
	bool aboveWindows() const { return m_aboveWindows; }
	void setAboveWindows(bool v);
	bool focusable() const { return m_focusable; }
	void setFocusable(bool v);
	int implicitWidth() const { return m_implicitWidth; }
	void setImplicitWidth(int w);
	int implicitHeight() const { return m_implicitHeight; }
	void setImplicitHeight(int h);
	QsRegion* mask() const { return m_mask; }
	void setMask(QsRegion* r);
	void setLayerNamespace(const QString& ns);
	QString layerNamespace() const { return m_layerNs; }
	void syncGeometry();
	Q_INVOKABLE void refreshMaskFlags();
	static void ensureWorkAreasIntact();
signals:
	void qsScreenChanged();
	void exclusiveZoneChanged();
	void exclusionModeChanged();
	void aboveWindowsChanged();
	void focusableChanged();
	void implicitWidthChanged();
	void implicitHeightChanged();
	void maskChanged();
protected:
	bool event(QEvent* ev) override;
	bool nativeEvent(const QByteArray& eventType, void* message, qintptr* result) override;
	void exposeEvent(QExposeEvent* ev) override;
	void showEvent(QShowEvent* ev) override;
	void hideEvent(QHideEvent* ev) override;
private:
	bool neverPaints() const;
	void applyWin32PanelFlags(bool activateIfFocusable = false);
	void registerAppBarIfNeeded(const QRect& r);
	void unregisterAppBar();
	QPointer<QsScreen> m_qsScreen; // its monitor can be unplugged while this window is open
	QsAnchors* m_anchors = nullptr;
	QsMargins* m_margins = nullptr;
	QsRegion* m_mask = nullptr;
	int m_exclusiveZone = 0;
	int m_exclusionMode = ExclusionMode::Normal;
	bool m_aboveWindows = true;
	bool m_focusable = false;
	int m_implicitWidth = 0;
	int m_implicitHeight = 0;
	bool m_appbarRegistered = false;
	// Warm panels keep their D3D11 device, scene graph and render thread while hidden so reopening is
	// instant; after a long idle spell they are released (m_cooled) and rebuilt on the next show.
	bool m_keepWarm = true;
	bool m_coolable = true;
	bool m_cooled = false;
	QTimer* m_coolTimer = nullptr;
	QString m_layerNs;
	QList<QObject*> m_nonVisual;
};

class FloatingWindow : public QQuickWindow {
	Q_OBJECT
	Q_CLASSINFO("DefaultProperty", "data")
	Q_PROPERTY(QQmlListProperty<QObject> data READ data)
	Q_PROPERTY(QsScreen* screen READ qsScreen WRITE setQsScreen NOTIFY qsScreenChanged)
	Q_PROPERTY(int implicitWidth READ implicitWidth WRITE setImplicitWidth NOTIFY layoutChanged)
	Q_PROPERTY(int implicitHeight READ implicitHeight WRITE setImplicitHeight NOTIFY layoutChanged)
	Q_PROPERTY(QSize minimumSize READ minimumSizeProp WRITE setMinimumSizeProp NOTIFY layoutChanged)
public:
	explicit FloatingWindow(QWindow* parent = nullptr);
	QQmlListProperty<QObject> data();
	QsScreen* qsScreen() const { return m_qsScreen.data(); }
	void setQsScreen(QsScreen* s) { m_qsScreen = s; emit qsScreenChanged(); }
	int implicitWidth() const { return m_implicitWidth; }
	void setImplicitWidth(int w);
	int implicitHeight() const { return m_implicitHeight; }
	void setImplicitHeight(int h);
	QSize minimumSizeProp() const { return minimumSize(); }
	void setMinimumSizeProp(const QSize& s) { setMinimumSize(s); emit layoutChanged(); }
signals:
	void qsScreenChanged();
	void layoutChanged();
protected:
	void showEvent(QShowEvent* ev) override;
	void hideEvent(QHideEvent* ev) override;
private:
	QPointer<QsScreen> m_qsScreen; // its monitor can be unplugged while this window is open
	int m_implicitWidth = 800;
	int m_implicitHeight = 600;
	QList<QObject*> m_nonVisual;
};

class QsAnchorRect : public QObject {
	Q_OBJECT
	Q_PROPERTY(qreal x READ x WRITE setX NOTIFY changed)
	Q_PROPERTY(qreal y READ y WRITE setY NOTIFY changed)
	Q_PROPERTY(qreal width READ width WRITE setWidth NOTIFY changed)
	Q_PROPERTY(qreal height READ height WRITE setHeight NOTIFY changed)
public:
	explicit QsAnchorRect(QObject* parent = nullptr) : QObject(parent) {}
	qreal x() const { return m_x; }
	void setX(qreal v) { m_x = v; emit changed(); }
	qreal y() const { return m_y; }
	void setY(qreal v) { m_y = v; emit changed(); }
	qreal width() const { return m_w; }
	void setWidth(qreal v) { m_w = v; emit changed(); }
	qreal height() const { return m_h; }
	void setHeight(qreal v) { m_h = v; emit changed(); }
signals:
	void changed();
private:
	qreal m_x = 0, m_y = 0, m_w = 0, m_h = 0;
};

class QsPopupAnchor : public QObject {
	Q_OBJECT
	Q_PROPERTY(QQuickItem* item READ item WRITE setItem NOTIFY changed)
	Q_PROPERTY(QWindow* window READ window WRITE setWindow NOTIFY changed)
	Q_PROPERTY(QsAnchorRect* rect READ rect CONSTANT)
	Q_PROPERTY(int adjustment READ adjustment WRITE setAdjustment NOTIFY changed)
public:
	explicit QsPopupAnchor(QObject* parent = nullptr)
		: QObject(parent), m_rect(new QsAnchorRect(this)) {
		connect(m_rect, &QsAnchorRect::changed, this, &QsPopupAnchor::changed);
	}
	QQuickItem* item() const { return m_item; }
	void setItem(QQuickItem* i) { m_item = i; emit changed(); }
	QWindow* window() const { return m_window; }
	void setWindow(QWindow* w) { m_window = w; emit changed(); }
	QsAnchorRect* rect() const { return m_rect; }
	int adjustment() const { return m_adj; }
	void setAdjustment(int v) { m_adj = v; emit changed(); }
	Q_INVOKABLE void updateAnchor() { emit changed(); }
signals:
	void changed();
private:
	QQuickItem* m_item = nullptr;
	QWindow* m_window = nullptr;
	QsAnchorRect* m_rect = nullptr;
	int m_adj = 0;
};

class PopupWindow : public QQuickWindow {
	Q_OBJECT
	Q_CLASSINFO("DefaultProperty", "data")
	Q_PROPERTY(QQmlListProperty<QObject> data READ data)
	Q_PROPERTY(QsPopupAnchor* anchor READ anchor CONSTANT)
	Q_PROPERTY(bool grabFocus READ grabFocus WRITE setGrabFocus NOTIFY layoutChanged)
	Q_PROPERTY(int implicitWidth READ implicitWidth WRITE setImplicitWidth NOTIFY layoutChanged)
	Q_PROPERTY(int implicitHeight READ implicitHeight WRITE setImplicitHeight NOTIFY layoutChanged)
public:
	explicit PopupWindow(QWindow* parent = nullptr);
	~PopupWindow() override;
	QQmlListProperty<QObject> data();
	QsPopupAnchor* anchor() const { return m_anchor; }
	bool grabFocus() const { return m_grabFocus; }
	void setGrabFocus(bool g);
	int implicitWidth() const { return m_implicitWidth; }
	void setImplicitWidth(int w);
	int implicitHeight() const { return m_implicitHeight; }
	void setImplicitHeight(int h);
	void reposition(bool activateIfGrab = false);
	bool containsGlobalScreenPoint(int sx, int sy) const;
	bool isGrabActive() const { return m_grabFocus && isVisible() && m_grabArmed; }
	quint64 grabGeneration() const { return m_grabGen; }
	Q_INVOKABLE void dismissFromGrab(quint64 expectedGen = 0);
signals:
	void layoutChanged();
protected:
	bool event(QEvent* ev) override;
	void showEvent(QShowEvent* ev) override;
	void hideEvent(QHideEvent* ev) override;
private:
	void syncGrabRegistration();
	QsPopupAnchor* m_anchor = nullptr;
	bool m_grabFocus = false;
	bool m_grabArmed = false;
	quint64 m_grabGen = 0;
	int m_implicitWidth = 300;
	int m_implicitHeight = 200;
	bool m_cooled = false;
	QTimer* m_coolTimer = nullptr;
	QList<QObject*> m_nonVisual;
};

// ============================================================================
// Quickshell.Io: Process, StdioCollector, SplitParser, FileView, IpcHandler
// ============================================================================
class StdioCollector : public QObject {
	Q_OBJECT
	Q_PROPERTY(QString text READ text NOTIFY textChanged)
	Q_PROPERTY(bool waitForEnd READ waitForEnd WRITE setWaitForEnd NOTIFY textChanged)
public:
	explicit StdioCollector(QObject* parent = nullptr) : QObject(parent) {}
	QString text() const { return m_text; }
	bool waitForEnd() const { return m_waitForEnd; }
	void setWaitForEnd(bool v) { m_waitForEnd = v; }
	void reset() { m_text.clear(); }
	// Puts back the text a reset() cleared when a builtin's output is byte-identical to its last run (no signals).
	void restoreSilently(const QString& t) { m_text = t; }
	void append(const QByteArray& bytes) {
		m_text.append(QString::fromUtf8(bytes));
		emit textChanged();
	}
	void finish() { emit streamFinished(); }
signals:
	void textChanged();
	void streamFinished();
private:
	QString m_text;
	bool m_waitForEnd = true;
};

class SplitParser : public QObject {
	Q_OBJECT
public:
	explicit SplitParser(QObject* parent = nullptr) : QObject(parent) {}
	void reset() { m_buf.clear(); }
	void feed(const QByteArray& bytes);
	void flush();
signals:
	void read(const QString& data);
private:
	QByteArray m_buf;
};

class QsProcess : public QObject, public QQmlParserStatus {
	Q_OBJECT
	Q_INTERFACES(QQmlParserStatus)
	Q_PROPERTY(QStringList command READ command WRITE setCommand NOTIFY commandChanged)
	Q_PROPERTY(bool running READ running WRITE setRunning NOTIFY runningChanged)
	Q_PROPERTY(bool stdinEnabled READ stdinEnabled WRITE setStdinEnabled NOTIFY stdinEnabledChanged)
	Q_PROPERTY(QVariantMap environment READ environment WRITE setEnvironment NOTIFY environmentChanged)
	Q_PROPERTY(bool clearEnvironment READ clearEnvironment WRITE setClearEnvironment NOTIFY clearEnvironmentChanged)
	Q_PROPERTY(QString workingDirectory READ workingDirectory WRITE setWorkingDirectory NOTIFY workingDirectoryChanged)
	Q_PROPERTY(QObject* stdout READ stdoutObj WRITE setStdoutObj NOTIFY stdoutChanged)
	Q_PROPERTY(QObject* stderr READ stderrObj WRITE setStderrObj NOTIFY stderrChanged)
public:
	explicit QsProcess(QObject* parent = nullptr);
	~QsProcess() override;
	QStringList command() const { return m_command; }
	void setCommand(const QStringList& c) { m_command = c; m_hotKind = -1; emit commandChanged(); }
	bool running() const { return m_running; }
	void setRunning(bool r);
	bool stdinEnabled() const { return m_stdinEnabled; }
	void setStdinEnabled(bool v) { if (m_stdinEnabled != v) { m_stdinEnabled = v; emit stdinEnabledChanged(); } }
	QVariantMap environment() const { return m_environment; }
	void setEnvironment(const QVariantMap& e) { m_environment = e; emit environmentChanged(); }
	bool clearEnvironment() const { return m_clearEnvironment; }
	void setClearEnvironment(bool v) { if (m_clearEnvironment != v) { m_clearEnvironment = v; emit clearEnvironmentChanged(); } }
	QString workingDirectory() const { return m_workingDirectory; }
	void setWorkingDirectory(const QString& d) { if (m_workingDirectory != d) { m_workingDirectory = d; emit workingDirectoryChanged(); } }
	QObject* stdoutObj() const { return m_stdout; }
	void setStdoutObj(QObject* o) { m_stdout = o; m_hasLastOut = false; emit stdoutChanged(); }
	QObject* stderrObj() const { return m_stderr; }
	void setStderrObj(QObject* o) { m_stderr = o; emit stderrChanged(); }
	Q_INVOKABLE void startDetached();
	Q_INVOKABLE void write(const QString& data);
	void classBegin() override {}
	void componentComplete() override;
signals:
	void commandChanged();
	void runningChanged();
	void stdinEnabledChanged();
	void environmentChanged();
	void clearEnvironmentChanged();
	void workingDirectoryChanged();
	void stdoutChanged();
	void stderrChanged();
	void started();
	void exited(int exitCode, int exitStatus);
private:
	void startProc();
	void stopProc();
	void emitStdoutBytes(const QByteArray& bytes, bool finishStream);
	void emitBarstatSample(bool baselineOnly = false);
	void finishBuiltinImmediate(const QByteArray& stdoutBytes, int exitCode = 0);
	// For builtins whose QML handler is a plain assignment: byte-identical output is not delivered again.
	void finishBuiltinDeduped(const QByteArray& stdoutBytes);
	bool tryStartBuiltinWindowsProc();
	bool tryStartHotBuiltin();
	int classifyHotBuiltin() const;
	void onUserPresentChanged(bool present);
	QStringList m_command;
	bool m_running = false;
	bool m_complete = false;
	bool m_stdinEnabled = false;
	QVariantMap m_environment;
	bool m_clearEnvironment = false;
	QString m_workingDirectory;
	QObject* m_stdout = nullptr;
	QObject* m_stderr = nullptr;
	QProcess* m_proc = nullptr;
	QTimer* m_builtinTimer = nullptr;
	quint64 m_prevIdle = 0;
	quint64 m_prevKernel = 0;
	quint64 m_prevUser = 0;
	bool m_hasCpuBaseline = false;
	bool m_prevLocked = false;
	// Cached classification of m_command for the builtins QML re-runs on a timer (-1 = not classified yet).
	int m_hotKind = -1;
	bool m_hasLastOut = false;
	QByteArray m_lastOut;
	QByteArray m_lastBarstatLine;
	QMetaObject::Connection m_sysConn;
};

class FileView : public QObject, public QQmlParserStatus {
	Q_OBJECT
	Q_INTERFACES(QQmlParserStatus)
	Q_PROPERTY(QString path READ path WRITE setPath NOTIFY pathChanged)
	Q_PROPERTY(bool watchChanges READ watchChanges WRITE setWatchChanges NOTIFY watchChangesChanged)
	Q_PROPERTY(bool printErrors READ printErrors WRITE setPrintErrors NOTIFY printErrorsChanged)
public:
	explicit FileView(QObject* parent = nullptr);
	~FileView() override;
	QString path() const { return m_path; }
	void setPath(const QString& p);
	bool watchChanges() const { return m_watch; }
	void setWatchChanges(bool w);
	bool printErrors() const { return m_printErrors; }
	void setPrintErrors(bool e) { m_printErrors = e; emit printErrorsChanged(); }
	Q_INVOKABLE QString text() const { return m_text; }
	Q_INVOKABLE void setText(const QString& content);
	Q_INVOKABLE void reload();
	void classBegin() override {}
	void componentComplete() override;
signals:
	void pathChanged();
	void watchChangesChanged();
	void printErrorsChanged();
	void loaded();
	void loadFailed(int error);
	void fileChanged();
private:
	void attachWatch();
	void onWatchEvent();
	QString resolvedPath() const;
	QString m_path;
	QString m_text;
	bool m_watch = false;
	bool m_printErrors = true;
	bool m_complete = false;
	qint64 m_lastMtimeMs = -1;
	qint64 m_lastSize = -1;
	// Subscription on the process-wide DirWatch (one watcher thread for every FileView, not one each).
	quint64 m_watchId = 0;
	QString m_watchPath;
};

class IpcHandler : public QObject {
	Q_OBJECT
	Q_PROPERTY(QString target READ target WRITE setTarget NOTIFY targetChanged)
public:
	explicit IpcHandler(QObject* parent = nullptr);
	~IpcHandler() override;
	QString target() const { return m_target; }
	void setTarget(const QString& t);
	static QVariant invokeTarget(const QString& target, const QString& fn, const QStringList& args, bool* ok);
signals:
	void targetChanged();
private:
	QString m_target;
};

// ============================================================================
// Quickshell singleton
// ============================================================================
class QuickshellSingleton : public QObject {
	Q_OBJECT
	Q_PROPERTY(QVariantList screens READ screens NOTIFY screensChanged)
public:
	explicit QuickshellSingleton(QObject* parent = nullptr);
	QVariantList screens() const { return m_screens; }
	Q_INVOKABLE QString env(const QString& name) const;
	Q_INVOKABLE void execDetached(const QVariant& argv) const;
	Q_INVOKABLE QString iconPath(const QString& name, const QVariant& fallback = QVariant()) const;
	void refreshScreens();
signals:
	void screensChanged();
private:
	QVariantList m_screens;
	QList<QsScreen*> m_owned;
	QList<QScreen*> m_ownedRaw;
};

// ============================================================================
// Quickshell.Hyprland (Live bridge to obuntu-win-wm.exe over \\.\pipe\obuntu-win-wm)
// ============================================================================
class HyprWorkspace : public QObject {
	Q_OBJECT
	Q_PROPERTY(int id READ id CONSTANT)
	Q_PROPERTY(QString name READ name CONSTANT)
	Q_PROPERTY(bool focused READ focused NOTIFY changed)
	Q_PROPERTY(bool active READ active NOTIFY changed)
	Q_PROPERTY(bool urgent READ urgent NOTIFY changed)
	Q_PROPERTY(ObjectModel* toplevels READ toplevels CONSTANT)
public:
	HyprWorkspace(int id, QObject* parent = nullptr, const QString& customName = QString())
		: QObject(parent),
		  m_id(id),
		  m_name(customName.isEmpty() ? QString::number(id) : customName),
		  m_toplevels(new ObjectModel(this)) {}
	int id() const { return m_id; }
	QString name() const { return m_name; }
	bool focused() const { return m_focused; }
	bool active() const { return m_active; }
	bool urgent() const { return m_urgent; }
	ObjectModel* toplevels() const { return m_toplevels; }
	void setFocused(bool f) { if (m_focused != f || m_active != f) { m_focused = f; m_active = f; emit changed(); } }
	void setUrgent(bool u) { if (m_urgent != u) { m_urgent = u; emit changed(); } }
signals:
	void changed();
private:
	int m_id = 1;
	QString m_name;
	bool m_focused = false;
	bool m_active = false;
	bool m_urgent = false;
	ObjectModel* m_toplevels = nullptr;
};

class HyprMonitor : public QObject {
	Q_OBJECT
	Q_PROPERTY(int id READ id CONSTANT)
	Q_PROPERTY(QString name READ name CONSTANT)
	Q_PROPERTY(bool focused READ focused CONSTANT)
	Q_PROPERTY(HyprWorkspace* activeWorkspace READ activeWorkspace NOTIFY changed)
public:
	explicit HyprMonitor(const QString& name, QObject* parent = nullptr) : QObject(parent), m_name(name) {}
	int id() const { return 0; }
	QString name() const { return m_name; }
	bool focused() const { return true; }
	HyprWorkspace* activeWorkspace() const { return m_activeWs; }
	void setActiveWorkspace(HyprWorkspace* ws) { if (m_activeWs != ws) { m_activeWs = ws; emit changed(); } }
signals:
	void changed();
private:
	QString m_name;
	HyprWorkspace* m_activeWs = nullptr;
};

class HyprToplevel : public QObject {
	Q_OBJECT
	Q_PROPERTY(QString address READ address CONSTANT)
	Q_PROPERTY(QString title READ title NOTIFY changed)
	Q_PROPERTY(QString appId READ appId NOTIFY changed)
	Q_PROPERTY(QString className READ appId NOTIFY changed)
	Q_PROPERTY(bool activated READ activated NOTIFY changed)
	Q_PROPERTY(HyprWorkspace* workspace READ workspace NOTIFY changed)
	Q_PROPERTY(QVariantMap lastIpcObject READ lastIpcObject NOTIFY changed)
	Q_PROPERTY(QObject* wayland READ wayland CONSTANT)
public:
	HyprToplevel(const QString& addr, const QString& title, const QString& appId,
	             bool focused, HyprWorkspace* ws, QObject* parent = nullptr);
	QString address() const { return m_addr; }
	QString title() const { return m_title; }
	QString appId() const { return m_appId; }
	bool activated() const { return m_focused; }
	HyprWorkspace* workspace() const { return m_ws; }
	QVariantMap lastIpcObject() const { return m_ipc; }
	QObject* wayland() { return this; }
	// Applies a fresh WM snapshot to this (stable) object; emits changed() only when something differs.
	bool update(const QString& title, const QString& appId, bool focused, HyprWorkspace* ws);
	// Reads the window's title from Windows right now and applies it if it differs from the cached one.
	bool syncLiveTitle();
	Q_INVOKABLE void activate();
	Q_INVOKABLE void close();
signals:
	void changed();
private:
	void rebuildIpc();
	QString m_addr, m_title, m_appId;
	bool m_focused = false;
	HyprWorkspace* m_ws = nullptr;
	QVariantMap m_ipc;
};

class HyprlandSingleton : public QObject {
	Q_OBJECT
	Q_PROPERTY(ObjectModel* workspaces READ workspaces CONSTANT)
	Q_PROPERTY(ObjectModel* toplevels READ toplevels CONSTANT)
	Q_PROPERTY(ObjectModel* monitors READ monitors CONSTANT)
	Q_PROPERTY(HyprWorkspace* focusedWorkspace READ focusedWorkspace NOTIFY stateChanged)
	Q_PROPERTY(HyprMonitor* focusedMonitor READ focusedMonitor CONSTANT)
	Q_PROPERTY(HyprToplevel* activeToplevel READ activeToplevel NOTIFY stateChanged)
public:
	explicit HyprlandSingleton(QObject* parent = nullptr);
	static HyprlandSingleton* instance();
	ObjectModel* workspaces() const { return m_workspaces; }
	ObjectModel* toplevels() const { return m_toplevels; }
	ObjectModel* monitors() const { return m_monitors; }
	HyprWorkspace* focusedWorkspace() const { return m_focusedWs; }
	HyprMonitor* focusedMonitor() const { return m_monitor; }
	HyprToplevel* activeToplevel() const { return m_activeTop; }
	QByteArray buildClientsJson() const;
	// Background-window titles are only re-fetched from the WM every 15 s; bring them up to date now.
	void refreshLiveTitles();
	Q_INVOKABLE void dispatch(const QString& request);
	Q_INVOKABLE void refreshWorkspaces();
	Q_INVOKABLE void refreshToplevels();
signals:
	void stateChanged();
	void rawEvent(const QVariant& event);
private:
	enum PollReason { PollTimer = 1, PollPush = 2, PollExplicit = 4 };
	void pollWm(int reason = PollExplicit);
	void onPollFinished(const QByteArray& raw, int reasons);
	void applyWmState(const QJsonObject& st, int reasons);
	void onWmPushSignal();
	void ensurePushEvent();
	void updatePollCadence();
	bool pushLive() const;
	QByteArray sendPipeRaw(const QByteArray& line);
	QJsonObject sendPipeJson(const QByteArray& line);
	ObjectModel* m_workspaces = nullptr;
	ObjectModel* m_toplevels = nullptr;
	ObjectModel* m_monitors = nullptr;
	QList<HyprWorkspace*> m_wsList;
	HyprWorkspace* m_minimizedWs = nullptr;
	QList<HyprToplevel*> m_ownedTops;
	HyprWorkspace* m_focusedWs = nullptr;
	HyprMonitor* m_monitor = nullptr;
	HyprToplevel* m_activeTop = nullptr;
	QByteArray m_lastRawState;
	QString m_lastActiveAddr;
	int m_lastActiveWsId = 1;
	QTimer m_poll;
	// --- push-driven refresh (Local\ObuntuWmStateChanged) ---
	QHash<quint64, HyprToplevel*> m_topByHwnd;
	QVariantList m_allTopsCache;
	QTimer m_coalesce;
	QObject* m_pushNotifier = nullptr;
	void* m_pushEvent = nullptr;
	bool m_pollInFlight = false;
	int m_pendingReasons = 0;
	bool m_wmPush = false;
	bool m_haveState = false;
	qint64 m_lastPollStartMs = 0;
	qint64 m_burstWindowStartMs = 0;
	int m_burstCount = 0;
	qint64 m_fastPollUntilMs = 0;
	qint64 m_signalWindowStartMs = 0;
	int m_signalCount = 0;
	qint64 m_lastLiveTitlesMs = -1000;
	QString m_structSig;
};

// ============================================================================
// Wayland ToplevelManager, DesktopEntries, UPower, Pipewire, Bluetooth, Polkit
// ============================================================================
class ToplevelManagerSingleton : public QObject {
	Q_OBJECT
	Q_PROPERTY(ObjectModel* toplevels READ toplevels CONSTANT)
public:
	explicit ToplevelManagerSingleton(HyprlandSingleton* hypr, QObject* parent = nullptr)
		: QObject(parent), m_hypr(hypr) {}
	ObjectModel* toplevels() const { return m_hypr->toplevels(); }
private:
	HyprlandSingleton* m_hypr = nullptr;
};

class DesktopAction : public QObject {
	Q_OBJECT
	Q_PROPERTY(QString id READ id CONSTANT)
	Q_PROPERTY(QString name READ name CONSTANT)
	Q_PROPERTY(QString icon READ icon CONSTANT)
public:
	DesktopAction(const QString& id, const QString& name, const QString& target,
	              const QString& mode, const QString& icon = QString(), QObject* parent = nullptr);
	QString id() const { return m_id; }
	QString name() const { return m_name; }
	QString icon() const { return m_icon; }
	Q_INVOKABLE void execute() const;
private:
	QString m_id, m_name, m_target, m_mode, m_icon;
};

class DesktopEntry : public QObject {
	Q_OBJECT
	Q_PROPERTY(QString id READ id CONSTANT)
	Q_PROPERTY(QString name READ name CONSTANT)
	Q_PROPERTY(QString genericName READ genericName CONSTANT)
	Q_PROPERTY(QString comment READ comment CONSTANT)
	Q_PROPERTY(QString icon READ icon CONSTANT)
	Q_PROPERTY(QString startupClass READ startupClass CONSTANT)
	Q_PROPERTY(QStringList categories READ categories CONSTANT)
	Q_PROPERTY(QStringList command READ command CONSTANT)
	Q_PROPERTY(bool noDisplay READ noDisplay CONSTANT)
	Q_PROPERTY(QVariantList actions READ actions CONSTANT)
public:
	DesktopEntry(const QString& id, const QString& name, const QString& launchTarget,
	             const QStringList& categories, const QString& startupClass,
	             const QString& comment = QString(), const QString& icon = QString(),
	             QObject* parent = nullptr);
	QString id() const { return m_id; }
	QString name() const { return m_name; }
	QString genericName() const { return m_comment; }
	QString comment() const { return m_comment; }
	QString icon() const { return m_icon; }
	QString startupClass() const { return m_startupClass; }
	QStringList categories() const { return m_categories; }
	QStringList command() const { return m_command; }
	bool noDisplay() const { return false; }
	QVariantList actions() const { return m_actions; }
	Q_INVOKABLE void execute() const;
private:
	QString m_id, m_name, m_target, m_comment, m_icon, m_startupClass;
	QStringList m_categories, m_command;
	QVariantList m_actions;
};

class DesktopEntriesSingleton : public QObject {
	Q_OBJECT
	Q_PROPERTY(ObjectModel* applications READ applications CONSTANT)
public:
	explicit DesktopEntriesSingleton(QObject* parent = nullptr);
	static DesktopEntriesSingleton* instance();
	ObjectModel* applications() const { return m_apps; }
	Q_INVOKABLE QVariant byId(const QString& id) const;
	Q_INVOKABLE QVariant heuristicLookup(const QString& query) const;
	QString iconTargetForQuery(const QString& query) const;
private:
	void scanWindowsApps();
	ObjectModel* m_apps = nullptr;
	QList<DesktopEntry*> m_entries;
	mutable QHash<QString, DesktopEntry*> m_dynamicEntries;
};

class UPowerDevice : public QObject {
	Q_OBJECT
	Q_PROPERTY(qreal percentage READ percentage NOTIFY changed)
	Q_PROPERTY(int state READ state NOTIFY changed)
	Q_PROPERTY(bool isPresent READ isPresent NOTIFY changed)
	Q_PROPERTY(bool isLaptopBattery READ isLaptopBattery NOTIFY changed)
	Q_PROPERTY(qint64 timeToFull READ timeToFull NOTIFY changed)
	Q_PROPERTY(qint64 timeToEmpty READ timeToEmpty NOTIFY changed)
	Q_PROPERTY(bool ready READ ready CONSTANT)
public:
	explicit UPowerDevice(QObject* parent = nullptr);
	qreal percentage() const { return m_pct; }
	int state() const { return m_state; }
	bool isPresent() const { return m_present; }
	bool isLaptopBattery() const { return m_present; }
	qint64 timeToFull() const { return m_timeToFull; }
	qint64 timeToEmpty() const { return m_timeToEmpty; }
	bool ready() const { return true; }
	void refresh();
signals:
	void changed();
private:
	qreal m_pct = 1.0;
	int m_state = 4; // FullyCharged
	bool m_present = false;
	qint64 m_timeToFull = 0;
	qint64 m_timeToEmpty = 0;
};

class UPowerSingleton : public QObject {
	Q_OBJECT
	Q_PROPERTY(UPowerDevice* displayDevice READ displayDevice CONSTANT)
public:
	explicit UPowerSingleton(QObject* parent = nullptr);
	UPowerDevice* displayDevice() const { return m_dev; }
private:
	UPowerDevice* m_dev = nullptr;
	int m_beat = 0;
};

class PwNodeAudio : public QObject {
	Q_OBJECT
	Q_PROPERTY(qreal volume READ volume WRITE setVolume NOTIFY changed)
	Q_PROPERTY(bool muted READ muted WRITE setMuted NOTIFY changed)
public:
	PwNodeAudio(const QString& deviceId, bool isSink, QObject* parent = nullptr, quint32 streamPid = 0);
	qreal volume() const { return m_volume; }
	void setVolume(qreal v);
	bool muted() const { return m_muted; }
	void setMuted(bool m);
	void updateFromSystem(qreal v, bool m);
	quint32 streamPid() const { return m_streamPid; }
signals:
	void changed();
private:
	QString m_deviceId;
	bool m_isSink = true;
	quint32 m_streamPid = 0;
	qreal m_volume = 0.5;
	bool m_muted = false;
};

class PwNode : public QObject {
	Q_OBJECT
	Q_PROPERTY(QString name READ name CONSTANT)
	Q_PROPERTY(QString description READ description CONSTANT)
	Q_PROPERTY(QString nickname READ nickname CONSTANT)
	Q_PROPERTY(bool isSink READ isSink CONSTANT)
	Q_PROPERTY(bool isStream READ isStream CONSTANT)
	Q_PROPERTY(PwNodeAudio* audio READ audio CONSTANT)
public:
	PwNode(const QString& deviceId, const QString& friendlyName, bool isSink,
	       QObject* parent = nullptr, bool isStream = false, quint32 streamPid = 0);
	QString name() const { return m_deviceId; }
	QString description() const { return m_friendly; }
	QString nickname() const { return m_friendly; }
	bool isSink() const { return m_isSink; }
	bool isStream() const { return m_isStream; }
	PwNodeAudio* audio() const { return m_audio; }
private:
	QString m_deviceId;
	QString m_friendly;
	bool m_isSink = true;
	bool m_isStream = false;
	PwNodeAudio* m_audio = nullptr;
};

class PipewireSingleton : public QObject {
	Q_OBJECT
	Q_PROPERTY(PwNode* defaultAudioSink READ defaultAudioSink NOTIFY defaultAudioSinkChanged)
	Q_PROPERTY(PwNode* defaultAudioSource READ defaultAudioSource NOTIFY defaultAudioSourceChanged)
	Q_PROPERTY(PwNode* preferredDefaultAudioSink READ defaultAudioSink WRITE setPreferredDefaultAudioSink NOTIFY defaultAudioSinkChanged)
	Q_PROPERTY(PwNode* preferredDefaultAudioSource READ defaultAudioSource WRITE setPreferredDefaultAudioSource NOTIFY defaultAudioSourceChanged)
	Q_PROPERTY(ObjectModel* nodes READ nodes CONSTANT)
public:
	explicit PipewireSingleton(QObject* parent = nullptr);
	PwNode* defaultAudioSink() const { return m_defaultSink; }
	PwNode* defaultAudioSource() const { return m_defaultSource; }
	void setPreferredDefaultAudioSink(PwNode* node);
	void setPreferredDefaultAudioSource(PwNode* node);
	ObjectModel* nodes() const { return m_nodes; }
	void refresh();
	// Called (GUI thread) when Core Audio reports a volume/mute change or a device change.
	void onAudioWatch(bool volumeChanged, bool defaultChanged, bool devicesChanged);
signals:
	void defaultAudioSinkChanged();
	void defaultAudioSourceChanged();
private:
	void syncDefaultVolumes();
	ObjectModel* m_nodes = nullptr;
	QList<PwNode*> m_owned;
	PwNode* m_defaultSink = nullptr;
	PwNode* m_defaultSource = nullptr;
	QTimer m_refreshDebounce;
};

class PwObjectTracker : public QObject {
	Q_OBJECT
	Q_PROPERTY(QVariantList objects READ objects WRITE setObjects NOTIFY objectsChanged)
public:
	explicit PwObjectTracker(QObject* parent = nullptr) : QObject(parent) {}
	QVariantList objects() const { return m_objs; }
	void setObjects(const QVariantList& o) { m_objs = o; emit objectsChanged(); }
signals:
	void objectsChanged();
private:
	QVariantList m_objs;
};

class BluetoothDevice : public QObject {
	Q_OBJECT
	Q_PROPERTY(QString name READ name CONSTANT)
	Q_PROPERTY(QString address READ address CONSTANT)
	Q_PROPERTY(bool paired READ paired NOTIFY changed)
	Q_PROPERTY(bool connected READ connected NOTIFY changed)
	Q_PROPERTY(bool trusted READ trusted WRITE setTrusted NOTIFY changed)
	Q_PROPERTY(bool batteryAvailable READ batteryAvailable NOTIFY changed)
	Q_PROPERTY(qreal battery READ battery NOTIFY changed)
public:
	BluetoothDevice(const QString& name, const QString& addr, bool paired, bool connected,
	                QObject* parent = nullptr, bool batteryAvailable = false, qreal battery = 1.0)
		: QObject(parent), m_name(name), m_addr(addr), m_paired(paired), m_connected(connected),
		  m_batteryAvailable(batteryAvailable), m_battery(battery) {}
	QString name() const { return m_name; }
	QString address() const { return m_addr; }
	bool paired() const { return m_paired; }
	bool connected() const { return m_connected; }
	bool trusted() const { return m_trusted; }
	void setTrusted(bool t) { m_trusted = t; emit changed(); }
	bool batteryAvailable() const { return m_batteryAvailable; }
	qreal battery() const { return m_battery; }
	void setBattery(bool avail, qreal level) {
		if (m_batteryAvailable != avail || qAbs(m_battery - level) > 0.005) {
			m_batteryAvailable = avail;
			m_battery = level;
			emit changed();
		}
	}
	void setPaired(bool p) { if (m_paired != p) { m_paired = p; emit changed(); } }
	void setConnected(bool c) { if (m_connected != c) { m_connected = c; emit changed(); } }
	Q_INVOKABLE void connect();
	Q_INVOKABLE void disconnect();
	Q_INVOKABLE void pair();
	Q_INVOKABLE void forget();
signals:
	void changed();
private:
	QString m_name, m_addr;
	bool m_paired = false, m_connected = false, m_trusted = false;
	bool m_batteryAvailable = false;
	qreal m_battery = 1.0;
};

class BluetoothAdapter : public QObject {
	Q_OBJECT
	Q_PROPERTY(bool enabled READ enabled WRITE setEnabled NOTIFY changed)
	Q_PROPERTY(bool discovering READ discovering WRITE setDiscovering NOTIFY changed)
	Q_PROPERTY(ObjectModel* devices READ devices CONSTANT)
public:
	explicit BluetoothAdapter(QObject* parent = nullptr);
	bool enabled() const { return m_enabled; }
	void setEnabled(bool on);
	bool discovering() const { return m_discovering; }
	void setDiscovering(bool on);
	ObjectModel* devices() const { return m_devices; }
	void refresh();
	void applyDeviceSnapshot(bool hasRadio, bool enabled, const QVariantList& rawList);
	bool hasRadio() const { return m_hasRadio; }
signals:
	void changed();
private:
	bool m_hasRadio = false;
	bool m_enabled = false;
	bool m_discovering = false;
	ObjectModel* m_devices = nullptr;
	QList<BluetoothDevice*> m_owned;
};

class BluetoothSingleton : public QObject {
	Q_OBJECT
	Q_PROPERTY(BluetoothAdapter* defaultAdapter READ defaultAdapter NOTIFY changed)
public:
	explicit BluetoothSingleton(QObject* parent = nullptr);
	BluetoothAdapter* defaultAdapter() const;
signals:
	void changed();
private:
	mutable BluetoothAdapter* m_adapter = nullptr;
	mutable bool m_probed = false;
};

class PolkitAgent : public QObject {
	Q_OBJECT
	Q_PROPERTY(bool active READ active CONSTANT)
	Q_PROPERTY(bool isActive READ isActive NOTIFY isActiveChanged)
	Q_PROPERTY(bool isRegistered READ isRegistered NOTIFY isRegisteredChanged)
	Q_PROPERTY(QObject* flow READ flow NOTIFY flowChanged)
public:
	explicit PolkitAgent(QObject* parent = nullptr) : QObject(parent) {}
	bool active() const { return false; }
	bool isActive() const { return false; }
	bool isRegistered() const { return true; }
	QObject* flow() const { return nullptr; }
signals:
	void isActiveChanged();
	void isRegisteredChanged();
	void flowChanged();
};

class QsIconImage : public QQuickPaintedItem {
	Q_OBJECT
	Q_PROPERTY(QString source READ source WRITE setSource NOTIFY changed)
	Q_PROPERTY(qreal implicitSize READ implicitSize WRITE setImplicitSize NOTIFY changed)
	Q_PROPERTY(bool mipmap READ mipmap WRITE setMipmap NOTIFY changed)
	Q_PROPERTY(bool asynchronous READ asynchronous WRITE setAsynchronous NOTIFY changed)
public:
	explicit QsIconImage(QQuickItem* parent = nullptr);
	QString source() const { return m_source; }
	void setSource(const QString& s);
	qreal implicitSize() const { return m_size; }
	void setImplicitSize(qreal s) { m_size = s; setImplicitWidth(s); setImplicitHeight(s); emit changed(); update(); }
	bool mipmap() const { return m_mipmap; }
	void setMipmap(bool m) { m_mipmap = m; emit changed(); }
	bool asynchronous() const { return m_async; }
	void setAsynchronous(bool a) { m_async = a; emit changed(); }
	void paint(QPainter* painter) override;
signals:
	void changed();
private:
	QString m_source;
	QImage m_img;
	qreal m_size = 16;
	bool m_mipmap = true;
	bool m_async = true;
};

class QsClippingRectangle : public QQuickItem {
	Q_OBJECT
	Q_PROPERTY(qreal radius READ radius WRITE setRadius NOTIFY changed)
	Q_PROPERTY(QColor color READ color WRITE setColor NOTIFY changed)
public:
	explicit QsClippingRectangle(QQuickItem* parent = nullptr) : QQuickItem(parent) { setClip(true); }
	qreal radius() const { return m_radius; }
	void setRadius(qreal r) { m_radius = r; emit changed(); }
	QColor color() const { return m_color; }
	void setColor(const QColor& c) { m_color = c; emit changed(); }
signals:
	void changed();
private:
	qreal m_radius = 0;
	QColor m_color = Qt::transparent;
};

class QsIpcServer : public QObject {
	Q_OBJECT
public:
	explicit QsIpcServer(QObject* parent = nullptr);
	void start(const QString& pipeName);
private:
	QLocalServer m_server;
};

void registerQmlModules(QQmlEngine& engine);
QString prepareQsImportMirror(const QString& rootQmlDir);

} // namespace qswin

QML_DECLARE_TYPEINFO(qswin::WlrLayershell, QML_HAS_ATTACHED_PROPERTIES)
