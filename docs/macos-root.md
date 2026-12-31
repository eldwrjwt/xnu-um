# The macOS root

`tools/macos-root/mkroot.sh` turns Apple's public installer of macOS 26.6.2 (25G83, for Intel Macs) into a folder that
a guest can use as its root. Apple's data stays in `$WORK/macos26` and never enters the repo. Nothing from the
installer is executed on the host; our scripts only read its files.

Each step is skipped when it is already done. Run single steps by name: `mkroot.sh import layer`. The commands for a
first setup are in [QUICKSTART.md](../QUICKSTART.md).

## From the installer to a folder

| step | what it does |
|---|---|
| `image` | builds the container with the unpacking tools |
| `catalog`, `download` | fetches Apple's catalogue and `InstallAssistant.pkg` over HTTPS; the only steps with network. The package is checked against Apple's list of checksums. |
| `pkg`, `dmg`, `zip` | unpacks one container after the other |
| `system`, `cryptex`, `apfs`, `mtree` | rebuilds the system volume and the cryptexes in `stage/`, with owners, modes and attributes |
| `verify` | checks the code signature hashes of every signed program and library, so a wrong byte is found here |
| `import` | copies `stage/` to `root/` in the form that [hostfs.md](hostfs.md) describes |
| `linkcheck` | compares the metadata of hard links with the installer's |

| folder in `$WORK/macos26` | size, about |
|---|---|
| `dl` | 18 GB |
| `zip` | 13 GB |
| `cryptex` | 5.8 GB |
| `stage` | 25 GB |
| `root` | 26 GB |

`mkroot.sh clean` lists what can be made again and how to move it to the trash. It removes nothing itself.

## Layers

`root/` is never changed. A guest sees a stack of folders joined by overlayfs. Its own changes go to the top one.

```
ovl/NAME/upper     what this guest wrote                       RUN=NAME
layer/autologin    a user that is logged in automatically      AUTOLOGIN=1
layer/lean         hides parts that cannot work here           LEAN=1 (default)
layer/warm         the work macOS does at its first boot       default when it exists
layer/xnu-um       our additions: mount helper, dyld cache     always
root               macOS as Apple ships it
```

| step | makes | boots a guest |
|---|---|---|
| `layer` | `xnu-um` | no |
| `warm` | `warm`: boots a new guest once, waits until it is quiet, and keeps the result. Keychains, privacy decisions and settings that belong to one machine are left out. | yes |
| `lean` | `lean` from `lean-hide.txt` and `lean-empty.txt` | no |
| `autologin` | `autologin`: the account `user` with an **empty password**, a plain wallpaper, less transparency, prepared caches. Needs `OSK=1`. | several times |

**Versions.** Each build makes a new folder `NAME-DATE` and then moves the link `NAME` to it. A file `NAME-DATE.base`
says on which other versions it was made. Guests that exist keep the versions they started with. `LAYER_SWITCH=0`
builds without moving the link; `LAYER=NAME TO=NAME-DATE mkroot.sh switch` moves it, also back.

After a new `layer`, make `warm`, `lean` and `autologin` again in this order. `LAYERS_ONLY=1 tools/run-macos.sh`
shows the stack a guest would get.

`OVL_FRESH=1` moves the guest's own folder aside and starts new. Do not change a layer in place: running guests use it.

## Another macOS version

`PROD` and `URL` at the top of `mkroot.sh` name the installer, and `ZIP` the archive in it. Only 26.6.2 has been
used with this tree. The kernel source and the kexts must fit the version. For macOS 27 see
[macos27.md](macos27.md); no script makes its root and layers yet.
