# desk

Widgets on the Wayland desktop: what a command prints, in a dark box under
the windows, exactly as big as the text. Colours from the command (`\e[...m`)
are kept and made readable on the box. Pure C: wayland-client, cairo, pango,
and wlr-layer-shell (niri, sway, Hyprland, river...).

Most of this code was written by Claude Opus (Anthropic), not by me.

```sh
desk          # start; the widgets are in ~/.config/desk/widgets
desk edit     # move them (again = save)
desk reload   # read the file again
desk quit
```

## The file

One widget a line, `#` starts a comment:

```
fetch "microfetch" on DP-1 at top-left 40,40 every 600
cow "fortune -s | cowsay" at bottom-right 40,40 every 1800
clock "date +%H:%M" at top-right 40,40 every 30
```

- `NAME "COMMAND"`: the command runs with `sh -c`;
- `on OUTPUT`: the screen (`niri msg outputs`); without it, the compositor picks;
- `at PLACE X,Y`: `top-left top top-right left center right bottom-left
  bottom bottom-right`, and how far from those edges;
- `every SECONDS`: run it again; without it, it runs once.

## Edit mode

`desk edit` dims the desktop and shows the widgets over the windows.

- drag a widget, or choose one with `Tab`: it snaps to the edges (at the
  `gap` from config.h) and to the middle of the screen, with a guide line;
- `1`-`9`: put it in a place like the numpad keys (`7` top-left, `5` the
  middle, `3` bottom-right);
- arrows: 1 px, with `Shift` 10 px;
- `Enter`: save to the file, `Esc`: cancel.

## Settings

Font, colours of the box, padding, the 16 terminal colours, guides:
`config.def.h` (copied to `config.h` on build).

## Build

```sh
make && sudo make install
```

Needs pkg-config, wayland-scanner, wayland, wayland-protocols,
wlr-protocols, cairo, pango.

MIT licence.
