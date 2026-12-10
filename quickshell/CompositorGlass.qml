pragma Singleton
// Liquid Glass drawn by Hyprland (the hypr-liquidglass plugin) instead of by MacShell.
//
// Every glass pane puts a GlassReg in itself. GlassReg reports where the pane is on its layer and how it should look; this
// singleton gathers them per layer + monitor and sends them to the plugin over Hyprland's socket. The plugin draws the glass
// from the real frame (windows, wallpaper, video), so MacShell no longer builds its own backdrops (wallpaper copies, window
// captures, its own video player) for glass at all.
//
// active = the plugin is loaded and MACSHELL_COMPOSITOR_GLASS is not 0 (~/.config/macshell/env). When it isn't, everything
// falls back to MacShell's own glass, unchanged.
import QtQuick
import Quickshell
import Quickshell.Io

Singleton {
    id: cg

    property bool pluginLoaded: false
    property bool probed: false          // the first check has answered (until then nobody should switch modes)
    readonly property bool active: pluginLoaded && Quickshell.env("MACSHELL_COMPOSITOR_GLASS") !== "0"

    // ── plugin present? (checked at start, then every 20 s: the plugin can be loaded / rebuilt after the shell started) ──
    Process {
        id: probe
        command: ["hyprctl", "liquidglass", "list"]
        running: true
        stdout: StdioCollector {
            onStreamFinished: {
                const was = cg.pluginLoaded;
                cg.pluginLoaded = text.indexOf("glass") >= 0;
                cg.probed = true;
                if (cg.pluginLoaded && !was) {           // new plugin instance or new shell: start from a clean slate
                    cg.lastSent = ({});
                    cg.send("liquidglass reset");
                    cg.dirty();
                }
            }
        }
    }
    Timer { interval: 20000; running: true; repeat: true; onTriggered: probe.running = true }

    // ── registry ──
    property var regs: []
    property var lastSent: ({})          // "<namespace> <monitor>" -> what the plugin has
    property bool pending: false

    function add(r) { if (regs.indexOf(r) < 0) regs.push(r); dirty(); }
    function remove(r) { const i = regs.indexOf(r); if (i >= 0) regs.splice(i, 1); dirty(); }
    // coalesce everything that changed in this event-loop turn into one message
    function dirty() { if (!pending) { pending = true; Qt.callLater(flush); } }

    function flush() {
        pending = false;
        if (!active) return;
        const groups = {};
        for (let i = 0; i < regs.length; i++) {
            const r = regs[i];
            if (!r || !r.layerKey) continue;
            if (!groups[r.layerKey]) groups[r.layerKey] = [];   // the layer is ours even while none of its glass shows
            const e = r.entry();
            if (e) groups[r.layerKey].push(e);
        }
        const cmds = [];
        for (const k in groups) {
            const s = groups[k].join("|");
            if (lastSent[k] !== s) { cmds.push("liquidglass set " + k + (s ? " " + s : "")); lastSent[k] = s; }
        }
        for (const k in lastSent)
            if (groups[k] === undefined) { cmds.push("liquidglass clear " + k); delete lastSent[k]; }
        for (let j = 0; j < cmds.length; j++) send(cmds[j]);
    }

    // ── Hyprland socket: one request per connection (Hyprland answers and closes) ──
    property var queue: []
    function send(m) { queue.push(m); if (!sock.connected) sock.connected = true; }   // m: one hyprctl command
    Socket {
        id: sock
        path: Quickshell.env("XDG_RUNTIME_DIR") + "/hypr/" + Quickshell.env("HYPRLAND_INSTANCE_SIGNATURE") + "/.socket.sock"
        parser: SplitParser { onRead: data => {} }
        onConnectedChanged: {
            if (connected) {
                write("[[BATCH]]" + cg.queue.join(";"));   // everything queued, in order, as one request
                cg.queue = [];
                sock.flush();
            } else if (cg.queue.length)
                connected = true;
        }
    }
}
