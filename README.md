# Workspace Menu

An Xfce panel plugin that shows the name of the current workspace. Click it for
a drop-down to switch, add, rename and delete workspaces.

![The drop-down under the panel](docs/screenshot.png)

## Install

Build it, then copy it into the system folders the panel reads plugins from
(that last part needs root):

    sudo apt install build-essential pkg-config libxfce4panel-2.0-dev libwnck-3-dev libxfconf-0-dev libgtk-3-dev
    make
    sudo make install
    xfce4-panel --add=workspace-menu

(Or right-click the panel → Panel → Add New Items → "Workspace Menu".)
Move it where you like with right-click → Move.

To try it first without installing anything, run `make preview`: it shows the same button in a normal window. It acts on your real workspaces.

To remove it: take it off the panel, then `sudo make uninstall`.

## Use

| Do this | To |
| --- | --- |
| Click the name | open the drop-down |
| Click a workspace, or Up/Down + Enter | go there |
| Pencil button, or F2 | rename (Enter saves, Esc cancels) |
| Trash button, or Del | delete |
| Drag a workspace up or down, or Ctrl+Up / Ctrl+Down | change the order |
| "New workspace", or Ins | add one at the end and go there |
| Scroll over the name | previous / next workspace |
| Esc, or click elsewhere | close |

The small number on each line is how many windows are on that workspace.

Deleting a workspace never closes windows: they move to the workspace before
it (after it, if you delete the first one), and you are asked first if there
are any. Any workspace can be deleted, not only the last one; the ones after
it keep their names and windows.

Reordering moves a workspace as a whole: its name and its windows go with it,
and you stay on the workspace you were looking at.

Names and the number of workspaces are saved in Xfce's own settings, so they
survive logout and show up the same in Xfce's Workspaces settings dialog.

## After changing the code

    make
    sudo make install
    xfce4-panel -r

## Files

- `src/workspace-menu.c` — the button, the drop-down, and the workspace changes
- `src/plugin.c` — puts the button in the panel
- `src/preview.c` — the stand-alone preview window
- `workspace-menu.desktop` — tells the panel the plugin exists

Built and tested on Xubuntu 26.04 (Xfce 4.20), in an X11 session. It does not
support Wayland sessions.

## License

MIT, see [LICENSE](LICENSE).
