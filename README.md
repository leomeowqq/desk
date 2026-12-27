# desk

Widgets on the Wayland desktop: what a command prints, in a dark box under
the windows, exactly as big as the text. The output is played onto a small
terminal screen, so colours, backgrounds and cursor moves work: pfetch and
fastfetch put their text next to the logo, and programs that never end,
like tty-clock, run in a terminal of their own and the widget follows it. Pure C: wayland-client, cairo, pango,
xkbcommon and wlr-layer-shell (niri, sway, Hyprland, river...).

Most of this code was written by Claude Opus (Anthropic), not by me.

```sh
desk          # start; the widgets are in ~/.config/desk/widgets
desk edit     # move them (again = save)
desk run cow  # run the command of one widget now
desk reload   # read the file again
desk quit
```

## The file

One widget a line, `#` starts a comment:

```
fetch "microfetch" on DP-1 at top-left 40,40 every 600
cow "fortune -s | cowsay" at bottom-right 40,40 every 1800
clock "tty-clock -c" at top-right 40,40 term 50x12
```

- `NAME "COMMAND"`: the command runs with `sh -c`; in the quotes write `\"`
  for `"` and `\\` for `\`, any other `\` stays as it is;
- `on OUTPUT`: the screen (`niri msg outputs`); without it, the compositor picks;
- `at PLACE X,Y`: `top-left top top-right left center right bottom-left
  bottom bottom-right`, and how far from those edges;
- `every SECONDS`: run it again; without it, it runs once, and then on
  `desk run NAME`;
- `term COLUMNSxROWS`: for a program that keeps drawing (tty-clock, btop):
  it runs in a terminal of this size, the box shows that terminal.

A command that prints nothing has no box, until it prints something. If it
prints nothing but complains (to stderr), the box shows the last lines of
that: `fetch: sh: 1: microfetch: not found`. Add `2>/dev/null` to the
command if its complaints are not worth a box.

`desk run NAME` updates a widget when something happens, from a key, a hook
or a script:

```
song "playerctl metadata title 2>/dev/null" at bottom-left 40,40
```
```sh
playerctl -F metadata title | while read -r _; do desk run song; done
```

If the command is still running, it runs once more when it ends.

## Edit mode

`desk edit` dims the desktop and shows the widgets over the windows. One that
has nothing to show now is a box with its name.

- `n`: a new widget: type the command, `Tab` to how often it runs, `Tab` to
  the terminal size (for `term`), `Enter`;
- `e` or a double click: change the chosen widget the same way;
- `Delete`: delete it;
- drag a widget, or choose one with `Tab`: it snaps to the edges (at the
  `gap` from config.h) and to the middle of the screen, with a guide line;
- `1`-`9`: put it in a place like the numpad keys (`7` top-left, `5` the
  middle, `3` bottom-right);
- arrows: 1 px, with `Shift` 10 px;
- `Enter`: save to the file, `Esc`: cancel. If the file was changed elsewhere
  while you were editing, that version is kept as `widgets.bak`.

## Settings

Font, colours of the box, padding, the 16 terminal colours, guides:
`config.def.h` (copied to `config.h` on build).

## Build

```sh
make && sudo make install
```

Needs pkg-config, wayland-scanner, wayland, wayland-protocols,
wlr-protocols, cairo, pango, libxkbcommon.

MIT licence.
