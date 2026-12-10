# hypr-liquidglass

macOS-style Liquid Glass for Hyprland shells, drawn by Hyprland itself.

A shell (made for [MacShell](https://github.com/0-ss/MacShell) on Quickshell, but any layer-shell client works) tells the
plugin where its glass panes are. Hyprland then draws each pane from the frame it is rendering at that moment: windows,
wallpaper, video, other layers. The glass is always current, costs one GPU pass per glass layer, and the shell no longer
has to capture or copy anything behind itself.

Each pane gets:

- refraction through a squircle bezel, with chromatic dispersion at the edge
- its own blur radius (from a mipmapped copy of the frame, independent of Hyprland's global blur setting)
- saturation, tint, light / dark glass, specular rim, inner shading, border ring, grain
- opacity, so panes fade with their menus

## How it works

The plugin hooks two Hyprland functions:

- `IHyprRenderer::blurMainFramebuffer`: for a layer with registered glass, it returns its own framebuffer instead of the
  blurred background. Inside each pane that framebuffer holds the glass; everywhere else on the layer it holds the frame
  unchanged.
- `CRenderPass::render`: when anything under a pane changes, the damage grows to the whole pane, since refraction reads
  from further away than the change itself.

The layer needs Hyprland's blur enabled (a layer rule with `blur = true`). With `ignore_alpha = 0`, a nearly invisible
mask (alpha 1/255) is enough to tell Hyprland where it may draw.

Tested with Hyprland 0.57 (Lua config). The hooks are found by name, so a Hyprland release that renames them needs a
plugin update; the plugin shows a notification and the shell can fall back to its own glass.

## Build

Needs the Hyprland headers (`pkg-config hyprland`) and GLES 3.

```sh
make
cp hypr-liquidglass.so ~/.local/lib/hyprland/
```

Rebuild after every Hyprland update.

## Hyprland config

`hyprland/liquidglass.lua` loads the plugin and adds the layer rules. Add your shell's layer namespaces to its list and
`require("liquidglass")` it from `hyprland.lua`.

Note: `hyprctl plugin load` and `hyprctl reload` drop layer rules that were added with `hyprctl eval`.

## Commands

Coordinates are logical px inside the layer surface.

```
hyprctl liquidglass set <namespace> <monitor> 'x,y,w,h,radius,bezel,thickness,dispersion,blur,tint,saturation,dark,rim,grain,magnify,rimTint,ringW,flatInner,opacity|...'
hyprctl liquidglass clear <namespace> <monitor>
hyprctl liquidglass reset        # forget everything (the shell restarted)
hyprctl liquidglass list
hyprctl liquidglass debug 0|1    # red = glass, blue = pass-through
```

Up to 24 panes per layer. Panes are separated by `|`, so several `set` commands fit in one `[[BATCH]]`.

## Quickshell side

`quickshell/` holds the two files MacShell uses:

- `CompositorGlass.qml`: a singleton that checks whether the plugin is loaded, collects the panes per layer and monitor,
  and sends only what changed over Hyprland's socket.
- `GlassReg.qml`: put one inside a pane. It draws the mask, follows the pane's position, size, scale and opacity (and
  those of every item above it), and reports its look.

```qml
Rectangle {
    radius: 16
    GlassReg {
        ns: "mybar"          // the layer's namespace (or a `glassNs` property on the window)
        radius: 16
        blur: 6
        tint: 0.15
        dark: true
    }
}
```

Set `MACSHELL_COMPOSITOR_GLASS=0` in the shell's environment to turn it off.

## License

MIT. The glass shader is a port of MacShell's `liquidglass.frag` (MIT).
