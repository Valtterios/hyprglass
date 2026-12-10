// One pane of compositor-drawn Liquid Glass (see CompositorGlass.qml).
// Put it inside the pane (it fills it). It
//   * draws a nearly invisible mask (alpha 1/255) so Hyprland knows it may draw the glass there (layer rule ignore_alpha = 0),
//   * reports the pane's rectangle on its layer, its look, and its effective opacity whenever any of those changes.
// Position / size / opacity / visibility changes of the pane AND of every item above it are followed, so a pane that moves
// with its menu, scales with the bar, or fades with its popover keeps its glass in step.
import QtQuick
import Quickshell

Item {
    id: gr
    anchors.fill: parent

    // layer namespace of the window this pane is in: the window's own glassNs property when it has one (MacBar's windows
    // set it on the window), else set it here
    property string ns: (QsWindow.window && QsWindow.window.glassNs) ? QsWindow.window.glassNs : "macbar"
    property real radius: 16
    property real bezel: 14
    property real thickness: 12
    property real dispersion: 0.25
    property real blur: 8
    property real tint: 0.18
    property real saturation: 1.5
    property bool dark: true
    property real rim: 0.6
    property real grain: 0
    property real magnify: 0
    property real rimTint: 0
    property real ringW: 0
    property real flatInner: 0
    property bool enabled: true

    readonly property bool on: CompositorGlass.active && enabled
    readonly property string layerKey: {
        const w = QsWindow.window;
        return (w && w.screen) ? ns + " " + w.screen.name : "";
    }

    Rectangle {
        anchors.fill: parent
        radius: gr.radius
        visible: gr.on
        color: Qt.rgba(0, 0, 0, 1 / 255)
    }

    function f(v) { return Math.round(v * 100) / 100; }
    function entry() {
        if (!on || !visible || width < 1 || height < 1) return "";
        let op = 1;
        for (let it = gr; it; it = it.parent) op *= it.opacity;
        if (op < 0.01) return "";
        const p = mapToItem(null, 0, 0), q = mapToItem(null, width, height);
        const s = (q.x - p.x) / width;                 // the pane's scale on screen (menus scale with the bar)
        return [p.x, p.y, q.x - p.x, q.y - p.y, radius * s, bezel * s, thickness * s, dispersion, blur * s, tint, saturation,
                dark ? 1 : 0, rim, grain, magnify, rimTint, ringW * s, flatInner, op].map(f).join(",");
    }

    readonly property string sig: [on, layerKey, radius, bezel, thickness, dispersion, blur, tint, saturation, dark, rim, grain,
                                   magnify, rimTint, ringW, flatInner, visible, width, height].join()
    onSigChanged: CompositorGlass.dirty()

    // follow geometry / opacity of the pane and everything above it
    property var hooked: []
    function poke() { CompositorGlass.dirty(); }
    function hook() {
        unhook();
        const list = [];
        for (let it = gr.parent; it; it = it.parent) {
            it.xChanged.connect(poke); it.yChanged.connect(poke);
            it.widthChanged.connect(poke); it.heightChanged.connect(poke);
            it.scaleChanged.connect(poke); it.opacityChanged.connect(poke);
            it.parentChanged.connect(rehook);
            list.push(it);
        }
        hooked = list;
    }
    function unhook() {
        for (const it of hooked) {
            try {
                it.xChanged.disconnect(poke); it.yChanged.disconnect(poke);
                it.widthChanged.disconnect(poke); it.heightChanged.disconnect(poke);
                it.scaleChanged.disconnect(poke); it.opacityChanged.disconnect(poke);
                it.parentChanged.disconnect(rehook);
            } catch (e) {}
        }
        hooked = [];
    }
    function rehook() { hook(); poke(); }

    Component.onCompleted: { hook(); CompositorGlass.add(gr); }
    Component.onDestruction: { unhook(); CompositorGlass.remove(gr); }
}
