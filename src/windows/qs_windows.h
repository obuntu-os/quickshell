#pragma once

#include <QColor>
#include <QFileSystemWatcher>
#include <QJsonObject>
#include <QLocalServer>
#include <QObject>
#include <QProcess>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QQmlListProperty>
#include <QQmlParserStatus>
#include <QQuickItem>
#include <QQuickWindow>
#include <QRectF>
#include <QScreen>
#include <QSize>
#include <QStringList>
#include <QTimer>
#include <QVariantList>
#include <QVariantMap>

namespace qswin {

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
		emit valuesChanged();
	}
signals:
	void valuesChanged();
private:
	QVariantList m_values;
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
	QScreen* raw() const { return m_screen; }
	QString name() const { return m_screen ? m_screen->name() : QStringLiteral("DISPLAY1"); }
	int width() const { return m_screen ? m_screen->geometry().width() : 1920; }
	int height() const { return m_screen ? m_screen->geometry().height() : 1080; }
	qreal devicePixelRatio() const { return m_screen ? m_screen->devicePixelRatio() : 1.0; }
signals:
	void geometryChanged();
private:
	QScreen* m_screen = nullptr;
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
	Q_PROPERTY(QQuickItem* item READ item WRITE setItem NOTIFY itemChanged)
	Q_PROPERTY(int intersection READ intersection WRITE setIntersection NOTIFY intersectionChanged)
public:
	explicit QsRegion(QObject* parent = nullptr) : QObject(parent) {}
	QQuickItem* item() const { return m_item; }
	void setItem(QQuickItem* i) { if (m_item != i) { m_item = i; emit itemChanged(); } }
	int intersection() const { return m_intersection; }
	void setIntersection(int v) { if (m_intersection != v) { m_intersection = v; emit intersectionChanged(); } }
signals:
	void itemChanged();
	void intersectionChanged();
private:
	QQuickItem* m_item = nullptr;
	int m_intersection = 0;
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
	void rebuild();
	QVariant m_model;
	QQmlComponent* m_delegate = nullptr;
	QVariantList m_instances;
	QList<QObject*> m_owned;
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
	explicit HyprlandFocusGrab(QObject* parent = nullptr) : QObject(parent) {}
	QVariantList windows() const { return m_windows; }
	void setWindows(const QVariantList& w) { m_windows = w; emit windowsChanged(); }
	bool active() const { return m_active; }
	void setActive(bool a) { if (m_active != a) { m_active = a; emit activeChanged(); } }
signals:
	void windowsChanged();
	void activeChanged();
	void cleared();
private:
	QVariantList m_windows;
	bool m_active = false;
};

class ScreencopyView : public QQuickItem {
	Q_OBJECT
	Q_PROPERTY(QVariant captureSource READ captureSource WRITE setCaptureSource NOTIFY changed)
	Q_PROPERTY(bool live READ live WRITE setLive NOTIFY changed)
	Q_PROPERTY(bool paintCursor READ paintCursor WRITE setPaintCursor NOTIFY changed)
	Q_PROPERTY(bool hasContent READ hasContent CONSTANT)
	Q_PROPERTY(QSize sourceSize READ sourceSize CONSTANT)
public:
	explicit ScreencopyView(QQuickItem* parent = nullptr) : QQuickItem(parent) {}
	QVariant captureSource() const { return m_src; }
	void setCaptureSource(const QVariant& s) { m_src = s; emit changed(); }
	bool live() const { return m_live; }
	void setLive(bool v) { m_live = v; emit changed(); }
	bool paintCursor() const { return m_cursor; }
	void setPaintCursor(bool v) { m_cursor = v; emit changed(); }
	bool hasContent() const { return false; }
	QSize sourceSize() const { return QSize(0, 0); }
signals:
	void changed();
private:
	QVariant m_src;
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
	explicit PowerProfilesSingleton(QObject* parent = nullptr) : QObject(parent) {}
	int profile() const { return m_profile; }
	void setProfile(int p) { if (m_profile != p) { m_profile = p; emit profileChanged(); } }
	bool hasPerformanceProfile() const { return true; }
signals:
	void profileChanged();
private:
	int m_profile = PowerProfile::Balanced;
};

class WlrLayershellAttached : public QObject {
	Q_OBJECT
	Q_PROPERTY(int layer READ layer WRITE setLayer NOTIFY changed)
	Q_PROPERTY(int keyboardFocus READ keyboardFocus WRITE setKeyboardFocus NOTIFY changed)
	Q_PROPERTY(int exclusionMode READ exclusionMode WRITE setExclusionMode NOTIFY changed)
	Q_PROPERTY(QString namespace READ ns WRITE setNs NOTIFY changed)
public:
	explicit WlrLayershellAttached(QObject* parent = nullptr) : QObject(parent) {}
	int layer() const { return m_layer; }
	void setLayer(int v) { if (m_layer != v) { m_layer = v; emit changed(); } }
	int keyboardFocus() const { return m_kb; }
	void setKeyboardFocus(int v) { if (m_kb != v) { m_kb = v; emit changed(); } }
	int exclusionMode() const { return m_excl; }
	void setExclusionMode(int v) { if (m_excl != v) { m_excl = v; emit changed(); } }
	QString ns() const { return m_ns; }
	void setNs(const QString& v) { if (m_ns != v) { m_ns = v; emit changed(); } }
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
	Q_PROPERTY(int exclusiveZone READ exclusiveZone WRITE setExclusiveZone NOTIFY layoutChanged)
	Q_PROPERTY(int exclusionMode READ exclusionMode WRITE setExclusionMode NOTIFY layoutChanged)
	Q_PROPERTY(bool aboveWindows READ aboveWindows WRITE setAboveWindows NOTIFY layoutChanged)
	Q_PROPERTY(bool focusable READ focusable WRITE setFocusable NOTIFY layoutChanged)
	Q_PROPERTY(int implicitWidth READ implicitWidth WRITE setImplicitWidth NOTIFY layoutChanged)
	Q_PROPERTY(int implicitHeight READ implicitHeight WRITE setImplicitHeight NOTIFY layoutChanged)
	Q_PROPERTY(QsRegion* mask READ mask WRITE setMask NOTIFY layoutChanged)
public:
	explicit PanelWindow(QWindow* parent = nullptr);
	~PanelWindow() override;
	QQmlListProperty<QObject> data();
	QsScreen* qsScreen() const { return m_qsScreen; }
	void setQsScreen(QsScreen* s);
	QsAnchors* anchors() const { return m_anchors; }
	QsMargins* margins() const { return m_margins; }
	int exclusiveZone() const { return m_exclusiveZone; }
	void setExclusiveZone(int z);
	int exclusionMode() const { return m_exclusionMode; }
	void setExclusionMode(int m) { if (m_exclusionMode != m) { m_exclusionMode = m; emit layoutChanged(); } }
	bool aboveWindows() const { return m_aboveWindows; }
	void setAboveWindows(bool v);
	bool focusable() const { return m_focusable; }
	void setFocusable(bool v);
	int implicitWidth() const { return m_implicitWidth; }
	void setImplicitWidth(int w);
	int implicitHeight() const { return m_implicitHeight; }
	void setImplicitHeight(int h);
	QsRegion* mask() const { return m_mask; }
	void setMask(QsRegion* r) { m_mask = r; emit layoutChanged(); }
	void syncGeometry();
signals:
	void qsScreenChanged();
	void layoutChanged();
protected:
	void showEvent(QShowEvent* ev) override;
private:
	void applyWin32PanelFlags();
	void registerAppBarIfNeeded(const QRect& r);
	void unregisterAppBar();
	QsScreen* m_qsScreen = nullptr;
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
	QsScreen* qsScreen() const { return m_qsScreen; }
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
private:
	QsScreen* m_qsScreen = nullptr;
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
	QQmlListProperty<QObject> data();
	QsPopupAnchor* anchor() const { return m_anchor; }
	bool grabFocus() const { return m_grabFocus; }
	void setGrabFocus(bool g) { if (m_grabFocus != g) { m_grabFocus = g; emit layoutChanged(); } }
	int implicitWidth() const { return m_implicitWidth; }
	void setImplicitWidth(int w);
	int implicitHeight() const { return m_implicitHeight; }
	void setImplicitHeight(int h);
	void reposition();
signals:
	void layoutChanged();
protected:
	void showEvent(QShowEvent* ev) override;
private:
	QsPopupAnchor* m_anchor = nullptr;
	bool m_grabFocus = false;
	int m_implicitWidth = 300;
	int m_implicitHeight = 200;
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
	Q_PROPERTY(QObject* stdout READ stdoutObj WRITE setStdoutObj NOTIFY stdoutChanged)
	Q_PROPERTY(QObject* stderr READ stderrObj WRITE setStderrObj NOTIFY stderrChanged)
public:
	explicit QsProcess(QObject* parent = nullptr);
	~QsProcess() override;
	QStringList command() const { return m_command; }
	void setCommand(const QStringList& c) { m_command = c; emit commandChanged(); }
	bool running() const { return m_running; }
	void setRunning(bool r);
	bool stdinEnabled() const { return m_stdinEnabled; }
	void setStdinEnabled(bool v) { if (m_stdinEnabled != v) { m_stdinEnabled = v; emit stdinEnabledChanged(); } }
	QObject* stdoutObj() const { return m_stdout; }
	void setStdoutObj(QObject* o) { m_stdout = o; emit stdoutChanged(); }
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
	void stdoutChanged();
	void stderrChanged();
	void started();
	void exited(int exitCode, int exitStatus);
private:
	void startProc();
	void stopProc();
	void emitStdoutBytes(const QByteArray& bytes, bool finishStream);
	void emitBarstatSample();
	bool tryStartBuiltinWindowsProc();
	QStringList m_command;
	bool m_running = false;
	bool m_complete = false;
	bool m_stdinEnabled = false;
	QObject* m_stdout = nullptr;
	QObject* m_stderr = nullptr;
	QProcess* m_proc = nullptr;
	QTimer* m_builtinTimer = nullptr;
	quint64 m_prevIdle = 0;
	quint64 m_prevKernel = 0;
	quint64 m_prevUser = 0;
	bool m_hasCpuBaseline = false;
};

class FileView : public QObject, public QQmlParserStatus {
	Q_OBJECT
	Q_INTERFACES(QQmlParserStatus)
	Q_PROPERTY(QString path READ path WRITE setPath NOTIFY pathChanged)
	Q_PROPERTY(bool watchChanges READ watchChanges WRITE setWatchChanges NOTIFY watchChangesChanged)
	Q_PROPERTY(bool printErrors READ printErrors WRITE setPrintErrors NOTIFY printErrorsChanged)
public:
	explicit FileView(QObject* parent = nullptr);
	QString path() const { return m_path; }
	void setPath(const QString& p);
	bool watchChanges() const { return m_watch; }
	void setWatchChanges(bool w);
	bool printErrors() const { return m_printErrors; }
	void setPrintErrors(bool e) { m_printErrors = e; emit printErrorsChanged(); }
	Q_INVOKABLE QString text() const { return m_text; }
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
	QString m_path;
	QString m_text;
	bool m_watch = false;
	bool m_printErrors = true;
	bool m_complete = false;
	QFileSystemWatcher m_watcher;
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
	HyprWorkspace(int id, QObject* parent = nullptr)
		: QObject(parent), m_id(id), m_name(QString::number(id)), m_toplevels(new ObjectModel(this)) {}
	int id() const { return m_id; }
	QString name() const { return m_name; }
	bool focused() const { return m_focused; }
	bool active() const { return m_active; }
	bool urgent() const { return false; }
	ObjectModel* toplevels() const { return m_toplevels; }
	void setFocused(bool f) { if (m_focused != f || m_active != f) { m_focused = f; m_active = f; emit changed(); } }
signals:
	void changed();
private:
	int m_id = 1;
	QString m_name;
	bool m_focused = false;
	bool m_active = false;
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
public:
	HyprToplevel(const QString& addr, const QString& title, const QString& appId,
	             bool focused, HyprWorkspace* ws, QObject* parent = nullptr);
	QString address() const { return m_addr; }
	QString title() const { return m_title; }
	QString appId() const { return m_appId; }
	bool activated() const { return m_focused; }
	HyprWorkspace* workspace() const { return m_ws; }
	QVariantMap lastIpcObject() const { return m_ipc; }
	Q_INVOKABLE void activate();
	Q_INVOKABLE void close();
signals:
	void changed();
private:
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
	ObjectModel* workspaces() const { return m_workspaces; }
	ObjectModel* toplevels() const { return m_toplevels; }
	ObjectModel* monitors() const { return m_monitors; }
	HyprWorkspace* focusedWorkspace() const { return m_focusedWs; }
	HyprMonitor* focusedMonitor() const { return m_monitor; }
	HyprToplevel* activeToplevel() const { return m_activeTop; }
	Q_INVOKABLE void dispatch(const QString& request);
	Q_INVOKABLE void refreshWorkspaces();
	Q_INVOKABLE void refreshToplevels();
signals:
	void stateChanged();
	void rawEvent(const QVariant& event);
private:
	void pollWm();
	QByteArray sendPipeRaw(const QByteArray& line);
	QJsonObject sendPipeJson(const QByteArray& line);
	ObjectModel* m_workspaces = nullptr;
	ObjectModel* m_toplevels = nullptr;
	ObjectModel* m_monitors = nullptr;
	QList<HyprWorkspace*> m_wsList;
	QList<HyprToplevel*> m_ownedTops;
	HyprWorkspace* m_focusedWs = nullptr;
	HyprMonitor* m_monitor = nullptr;
	HyprToplevel* m_activeTop = nullptr;
	QByteArray m_lastRawState;
	QTimer m_poll;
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

class DesktopEntriesSingleton : public QObject {
	Q_OBJECT
	Q_PROPERTY(ObjectModel* applications READ applications CONSTANT)
public:
	explicit DesktopEntriesSingleton(QObject* parent = nullptr)
		: QObject(parent), m_apps(new ObjectModel(this)) {}
	ObjectModel* applications() const { return m_apps; }
	Q_INVOKABLE QVariant byId(const QString&) const { return QVariant(); }
	Q_INVOKABLE QVariant heuristicLookup(const QString&) const { return QVariant(); }
private:
	ObjectModel* m_apps = nullptr;
};

class UPowerDevice : public QObject {
	Q_OBJECT
	Q_PROPERTY(qreal percentage READ percentage NOTIFY changed)
	Q_PROPERTY(int state READ state NOTIFY changed)
	Q_PROPERTY(bool isPresent READ isPresent NOTIFY changed)
	Q_PROPERTY(bool ready READ ready CONSTANT)
public:
	explicit UPowerDevice(QObject* parent = nullptr);
	qreal percentage() const { return m_pct; }
	int state() const { return m_state; }
	bool isPresent() const { return m_present; }
	bool ready() const { return true; }
	void refresh();
signals:
	void changed();
private:
	qreal m_pct = 1.0;
	int m_state = 4; // FullyCharged
	bool m_present = false;
};

class UPowerSingleton : public QObject {
	Q_OBJECT
	Q_PROPERTY(UPowerDevice* displayDevice READ displayDevice CONSTANT)
public:
	explicit UPowerSingleton(QObject* parent = nullptr);
	UPowerDevice* displayDevice() const { return m_dev; }
private:
	UPowerDevice* m_dev = nullptr;
	QTimer m_timer;
};

class PipewireSingleton : public QObject {
	Q_OBJECT
	Q_PROPERTY(QVariant defaultAudioSink READ nullObj CONSTANT)
	Q_PROPERTY(QVariant defaultAudioSource READ nullObj CONSTANT)
	Q_PROPERTY(QVariant preferredDefaultAudioSink READ nullObj CONSTANT)
	Q_PROPERTY(QVariant preferredDefaultAudioSource READ nullObj CONSTANT)
	Q_PROPERTY(ObjectModel* nodes READ nodes CONSTANT)
public:
	explicit PipewireSingleton(QObject* parent = nullptr)
		: QObject(parent), m_nodes(new ObjectModel(this)) {}
	QVariant nullObj() const { return QVariant(); }
	ObjectModel* nodes() const { return m_nodes; }
private:
	ObjectModel* m_nodes = nullptr;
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

class BluetoothSingleton : public QObject {
	Q_OBJECT
	Q_PROPERTY(QVariant defaultAdapter READ defaultAdapter CONSTANT)
public:
	explicit BluetoothSingleton(QObject* parent = nullptr) : QObject(parent) {}
	QVariant defaultAdapter() const { return QVariant(); }
};

class PolkitAgent : public QObject {
	Q_OBJECT
	Q_PROPERTY(bool active READ active CONSTANT)
public:
	explicit PolkitAgent(QObject* parent = nullptr) : QObject(parent) {}
	bool active() const { return false; }
};

class QsIconImage : public QQuickItem {
	Q_OBJECT
	Q_PROPERTY(QString source READ source WRITE setSource NOTIFY changed)
	Q_PROPERTY(qreal implicitSize READ implicitSize WRITE setImplicitSize NOTIFY changed)
	Q_PROPERTY(bool mipmap READ mipmap WRITE setMipmap NOTIFY changed)
	Q_PROPERTY(bool asynchronous READ asynchronous WRITE setAsynchronous NOTIFY changed)
public:
	explicit QsIconImage(QQuickItem* parent = nullptr) : QQuickItem(parent) {}
	QString source() const { return m_source; }
	void setSource(const QString& s) { m_source = s; emit changed(); }
	qreal implicitSize() const { return m_size; }
	void setImplicitSize(qreal s) { m_size = s; setImplicitWidth(s); setImplicitHeight(s); emit changed(); }
	bool mipmap() const { return m_mipmap; }
	void setMipmap(bool m) { m_mipmap = m; emit changed(); }
	bool asynchronous() const { return m_async; }
	void setAsynchronous(bool a) { m_async = a; emit changed(); }
signals:
	void changed();
private:
	QString m_source;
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
