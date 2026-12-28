![Descry — a keyboard-driven markdown editor in C, SDL2 & Lua](./banner-image.png)

# Descry

A keyboard-driven markdown editor in C, SDL2, and Lua. Aims at the
Obsidian / Lite XL ergonomics — vault sidebar, wiki links, full
preview rendering, plugin host — without the Electron tax.

![Descry preview mode](./docs/screenshots/preview.png)

---

## What works

- **Live preview** of CommonMark via [md4c](https://github.com/mity/md4c)
  — headings, lists, task lists, code fences, block quotes, tables,
  inline styles, links, soft and hard breaks.
- **Images** in preview — local `png` / `jpg` / `svg` / `webp` / `gif` /
  `bmp`, with animated WebP and GIF playing while on screen, and `http(s)`
  URLs fetched on a background thread and cached on disk. SVG goes
  through nanosvg plus a second pass for the `<text>`, logo `<image>`
  and rounded-corner `<clipPath>` nanosvg ignores, so a README's
  shields.io badges keep their labels, logos and corners.
- **Edit mode** with a real text buffer (undo/redo, multi-byte caret,
  selection, smart Enter for lists, auto-pairs, find/replace). Soft
  word wrap on by default; toggle off (Alt+Z) for a horizontal
  scrollbar with arrow buttons.
- **Tabs** — several files open at once, lossless switching (each tab
  keeps its text, cursor, scroll, and undo), reopened on next launch.
  A toggleable **split live-preview** (Ctrl+\\) renders the active file
  source-left / preview-right.
- **Vault sidebar** with collapsible folders, drag-and-drop reorder,
  right-click context menu, recents tracking, and **image files** that
  open straight into the preview pane. Every file in the vault is listed;
  ones Descry can't open (`.json`, `.diff`, ...) are dimmed and can still
  be moved, renamed, deleted or revealed.
- **Wiki links** `[[note name]]` resolve case-insensitively across the
  vault; backlinks panel shows every note that points at the current
  one. Typing `[[` opens an auto-complete list of every note, each row
  showing its path relative to the vault root so two notes called
  "index" stay distinguishable.
- **Obsidian reading view** — `[[note|alias]]`, `[[note#Heading]]`,
  `[[#Heading]]` and `[[folder/note]]` show just their text; frontmatter
  `aliases` resolve too, and clicking a link to a note that doesn't exist
  offers to create it. `[text](#heading)` jumps to the heading.
  `==highlight==` marks text, `%%comments%%` are hidden, and callouts
  (`> [!note] Title`, `[!warning]-` to start folded, click the title to
  fold) render as coloured boxes.
- **Editable properties** — frontmatter shows as a properties table you
  can edit from the preview, like Obsidian's. Dates (`2026-12-18`,
  `2026-12-18T14:30`) open a calendar picker, `true` / `false` are
  checkboxes, lists (tags, aliases, `[a, b]` or `- a` lines) and text
  open an edit box; click the title to rename it, **+ Add property** to
  add one, right-click a row to remove it. Empty properties take their
  type from `.obsidian/types.json`. Each edit rewrites only that
  property's lines, keeps the note's list style, quoting and line
  endings, and is one undo step.
- **Tags** `#tag` are the vault's other relation: where `[[…]]` points
  at one file, `#…` names a subject any number of notes can share.
  Highlighted in both edit and preview, clickable in preview to search
  the vault for them, and offered by an auto-complete list (with the
  same path column) when you type `#` mid-line. The tag panel
  (Ctrl+Shift+G) ranks every tag in the vault by use.
- **Outline panel** auto-generated from headings, pinned or modal.
- **Find / Replace** with regex, case-insensitive, whole-word, live
  match count, caret-aware editing, click-to-position. Searches the
  raw source in edit mode and the rendered text in preview so the
  highlights line up in either view.
- **Vault-wide search** across every note with a results overlay.
- **Quick switcher** (Ctrl+P) — recents-first, fuzzy match.
- **Command palette** (Ctrl+Shift+P) — every action plus every
  Lua-registered plugin action with a category chip and bound
  shortcut.
- **Plugin host** — drop `*.lua` in `data/plugins/`, register actions
  with `descry.register_action("name", fn)`, and do real work: read and
  edit the open document (`descry.buffer.*`), list/refresh/open vault
  notes (`descry.vault.*`, `descry.open`), run other actions
  (`descry.invoke`), and subscribe to `open` / `save` / `text_change` /
  `mode_change` / `vault_change` events (`descry.on`). Surface output
  with `descry.notify` / `descry.dialog`, ask with `descry.confirm` /
  `descry.prompt`. Declare typed settings with `descry.config(key,
  default, {type=…})` and they get a real editor: the Plugins overlay
  lists every loaded file, its actions, an on/off switch, a per-plugin
  **settings** modal (toggles, choices, validated numbers) and a
  hot-reload button.
- **LaTeX math** — inline `$…$` and display `$$…$$` are typeset like
  Obsidian's MathJax: fractions, roots, sub/superscripts, big operators
  with limits, `\left…\right` delimiters, matrices, `cases`, `aligned`,
  accents, `\mathbb`/`\mathcal`/`\text`, colours, and the usual symbol
  set, in Latin Modern Math (embedded; GUST Font License). A `$$…$$`
  paragraph is a centred display block; an unknown command shows in red.
- **Reading view extras** — fenced code is syntax-highlighted (30-odd
  languages, diff included); footnotes `[^1]` become numbered marks that
  jump to a footnotes list at the end; raw HTML renders (`<kbd>`, `<sup>`,
  `<sub>`, `<mark>`, `<u>`, `<details>`/`<summary>`, `<br>`, `<img>`,
  entities), nested quotes get a bar per level, and `~~strike~~` is drawn.
- **Graph view** (Ctrl+Shift+M) — a force-directed map of the vault's
  relation graph: one node per note, one per `#tag`, an edge per wiki
  link and per tag mention. Node size scales with degree, the current
  note is highlighted; drag to pan, scroll to zoom, click a note to
  open it or a tag to search for it.
- **Navigation history** — every note you open and every deliberate
  jump (outline heading, Go to line, a followed link) is recorded, so
  Ctrl+[ walks back to where you were, caret and scroll included, and
  Ctrl+] returns. The Go menu gathers the rest: Go to File, Line,
  Heading and Tag, plus "Last edit" to hop back to where you were last
  typing.
- **Spell check** — opt-in (`spellcheck = true` in `settings.lua`),
  dictionary-driven red squiggles under unknown words in the editor.
  Points at a system word list or your own `dictionary_path`; "Add to
  dictionary" remembers words in `data/.dictionary_user`.
- **Editing comforts** — Ctrl+B / Ctrl+I / Ctrl+` toggle bold, italic and
  code on the selection (pressing again removes them); Ctrl+K makes a link,
  taking the URL from the clipboard; pasting a URL over selected text links
  it. Alt+Up/Down move lines, Shift+Alt+Down duplicates them, Tab and
  Shift+Tab indent and outdent selections and list items. Each is one undo
  step. With text selected, the status bar counts its words.
- **Table generator** — Edit → Insert Table… asks for a size (`3x4`) and
  inserts an aligned blank table with the first header selected. Select
  rows copied from a spreadsheet (tab-separated) or a CSV first, and it
  turns them into a Markdown table instead.
- **Auto save** (File → Auto Save, off by default) — saves a note a second
  after you stop typing, when you switch tabs and when Descry loses focus,
  never over a file that changed on disk meanwhile.
- **Zoom** — Ctrl+= / Ctrl+- / Ctrl+0 or Ctrl+wheel scale all the text,
  remembered across launches. **Reopen Closed Tab** (Ctrl+Shift+T) brings
  back the last tabs you closed. The sidebar's right-click menu copies a
  file's path, or a link to it (`[[note]]`, `![](images/x.png)`).
- **Theme and font pickers** — Settings → Theme (or Help → Themes…) shows
  every theme as a miniature window; type to filter, arrows preview live,
  Enter keeps, Esc puts the old one back. The IDE / Text / Code font rows
  open a grid where each font shows itself, with a mono tag and an
  "Other font file…" card for any `.ttf` / `.otf`.
- **Paste images** — Ctrl+V with an image on the clipboard (a screenshot,
  "Copy image" in a browser) saves it as `images/<note>-<time>.png` next to
  the note and inserts `![](images/...)` on its own line. Text on the
  clipboard always wins. Linux needs `wl-paste` (Wayland) or `xclip` (X11).
- **Local images, however they are written** — relative to the note,
  `%20`-escaped names, a leading `/` for the vault root, and Obsidian's
  `![[pic.png]]` / `![[pic.png|300]]`, found by name anywhere in the vault.
  A plain link to a local picture, `[label](./images/shot.png)`, shows the
  picture under the link.
- **Path completion** — typing `](` in the editor lists the vault's files as
  paths relative to the note (only images after `![`); Enter inserts one.
- **Image files** open in a viewer that shows the size and the `![](...)`
  line to embed it from a note next to it or at the top of the vault, with
  a copy button.
- **Export** — File → Export HTML (Ctrl+Shift+E) writes `note.html`; Export
  PDF prints that page to `note.pdf` with Edge, Chrome, Chromium or Brave in
  headless mode (Edge ships with Windows). Without one of those, it writes
  the HTML and tells you to print it from a browser.
- **Live sidebar** — files added, renamed or deleted outside Descry
  (Explorer, Finder, git, sync clients) show up on their own. The OS does
  the watching (change notifications on Windows, FSEvents on macOS,
  inotify on Linux), so nothing is polled and an idle Descry stays idle.
- **Remote images** — `![](https://...)` images (README badges,
  screenshots) are fetched in the background on Windows and cached. Set
  `remote_images = false` in `settings.lua` to never contact a server
  just because a note was opened.
- **In-app modals** for Save / Save As / Rename / New File — no
  native Win32 dialogs, full keyboard nav, sidebar-style file
  browser.
- **Custom title bar** with File / Edit / View / Help menus, aero
  snap, drag-to-move, min/maximize/close, working under
  `SDL_WINDOW_BORDERLESS` via a WS_THICKFRAME + WM_NCCALCSIZE
  trick.
- **Hisashi menubar** (Windows) — opt-in in Settings; File/Edit/View/Help
  move into [Hisashi](https://github.com/fezcode/hisashi)'s macOS-style
  menubar and the in-app strip hides while connected.
- **Live resize indicator** — a centered `W x H` badge plus a window
  outline render while the user drags an edge. The resize loop pumps
  through an SDL event watch so the indicator animates during the
  drag, not after.
- **Plugin actions, Ctrl+click external links, image preview,
  About dialog, settings persistence, theme picker, keybinding
  editor, daily-notes, HTML export, ASCII-art table aligner** ...

---

## Screenshots

### Image embeds in preview

![Image rendering](docs/screenshots/images.png)

### Wiki links and quote blocks

![Wiki links](docs/screenshots/wiki-links.png)

### Tags, lists, mid-line styling

![Tags and lists](docs/screenshots/tags-and-lists.png)

### Knit theme

Ported from [Fezcodex](https://fezcode.com)'s Knit theme: the window becomes
a hand-knitted sweater. Chrome, sidebar and status bar are stockinette wool,
labels are charted in a stitch font, Fair Isle bands frame the page and the
note sits on a cream felt patch with a red running stitch. Edit mode stays on
the wool inside a gold stitch. Pick **Knit** under Settings → Theme.

![Knit theme, preview](docs/screenshots/knit-preview.png)

![Knit theme, live preview split](docs/screenshots/knit-split.png)

### Scriptorium theme

An illuminated manuscript: parchment, sepia ink, cinnabar rubrics and gold
leaf. Every border is a row of cross stitches, the chrome is lettered in a
pixel hand of capitals and small capitals, and the counts in the status bar
are Roman numerals. In preview the note's opening paragraph gets an
illuminated drop cap and a snail closes the page; a candle at the foot of the
sidebar burns while the note has unsaved changes. Note text keeps your own
fonts. Pick **Scriptorium** under Settings → Theme.

![Scriptorium theme, preview](docs/screenshots/scriptorium-preview.png)

![Scriptorium theme, live preview split](docs/screenshots/scriptorium-split.png)

### Ember theme

The editor from [fezcode.com/projects/descry](https://fezcode.com/projects/descry/):
near-black warm ink, cream text, ember-orange links with a dotted underline,
teal `#tag` chips and inline code on chips. Pick **Ember** under
Settings → Theme.

---

## Stack

| Layer            | Library                                          |
|------------------|--------------------------------------------------|
| Language         | C11                                              |
| Window / input   | SDL2                                             |
| Glyph cache      | FreeType + HarfBuzz                              |
| Markdown parser  | [md4c](https://github.com/mity/md4c) (vendored)  |
| Scripting        | Lua 5.4 (vendored)                               |
| SVG icons / pills| [nanosvg](https://github.com/memononen/nanosvg) (vendored) |
| Image decode     | libpng, libjpeg, libwebp (GIF: `anim.c`)         |
| Anti-aliasing    | custom analytic signed-distance-field pill rasterizer |
| Build            | CMake + Ninja                                    |

No GTK, no Qt, no web view, no JS runtime. The compiled binary is a
single `descry.exe` plus its DLL dependencies (SDL2, FreeType,
HarfBuzz, libpng, libjpeg, libwebp).

---

## Building

### Windows (MSYS2 MinGW-w64)

```sh
pacman -S mingw-w64-x86_64-{gcc,cmake,ninja,SDL2,freetype,harfbuzz,libpng,libjpeg-turbo,libwebp}
cmake -G Ninja -B build
ninja -C build
./build/descry.exe
```

`build.ps1` wraps the same two commands and additionally bundles the MinGW
runtime DLLs next to the exe; `build.ps1 -Installer` packages
`dist/Descry-Setup-<version>.exe`.

#### Windows Defender false positives

A freshly built `descry.exe` can be quarantined as
`Trojan:Win32/Bearfoos.A!ml`. The `!ml` suffix means a machine-learning
verdict rather than a signature match, and `Bearfoos.A` is Defender's
catch-all bucket for unsigned binaries it has never seen before. Descry is
clean — VirusTotal agrees — but a brand-new unsigned build starts from zero
reputation, so the build is set up to give the classifier as little to work
with as possible:

- `resources/descry.rc.in` stamps a full `VERSIONINFO` block (company,
  product, description, version) into the exe, generated from the
  `DESCRY_VERSION` define in `src/version.h` so it cannot drift.
- The exe links with `--dynamicbase --high-entropy-va --nxcompat`, so it
  opts into ASLR and DEP instead of shipping with MinGW's defaults off.
- `lua_host_create()` removes `os.execute`, `os.exit`, `io.popen` and
  `package.loadlib` from the plugin sandbox, so the embedded interpreter
  cannot spawn processes or load native code (see
  [Security](#security) for the rest of the sandbox).
- The Forge installer is no longer built stripped (`-s -w`).

The durable fix is a code-signing certificate. `tools/sign.ps1` signs
whatever you point it at when `DESCRY_SIGN_THUMBPRINT` or
`DESCRY_SIGN_PFX` is set in the environment, and `build.ps1 -Sign` routes
the exe (and the installer, with `-Installer`) through it. For local work
only, `tools/make-dev-cert.ps1` mints a self-signed certificate and trusts
it on this machine; that helps nobody else's computer. If Defender is
eating your builds mid-iteration, run `tools/dev-defender-setup.ps1` from
an elevated shell — it restores what was quarantined and excludes `build/`,
`dist/` and the install directory.

### macOS (Homebrew)

Apple Silicon and Intel both work; the app renders crisp on Retina and
falls back to system fonts (Menlo) automatically.

```sh
brew install cmake ninja pkg-config sdl2 freetype harfbuzz libpng jpeg webp
# Apple Silicon Homebrew lives under /opt/homebrew; on Intel use /usr/local.
# libjpeg is keg-only, so point pkg-config at it explicitly:
export PKG_CONFIG_PATH="/opt/homebrew/opt/jpeg/lib/pkgconfig:/opt/homebrew/lib/pkgconfig"
cmake -G Ninja -B build
ninja -C build
./build/descry
```

**Package as a double-clickable app.** To get a self-contained `Descry.app`
(SDL/FreeType/HarfBuzz dylibs bundled inside, HiDPI-aware, ad-hoc signed so it
launches locally) instead of running the binary from a terminal:

```sh
brew install dylibbundler      # bundles the dylibs into the app
./package_macos.sh             # -> build/Descry.app
./package_macos.sh --dmg       # also -> dist/Descry-<version>.dmg (drag to /Applications)
```

For distribution to other Macs, sign with a Developer ID
(`--sign "Developer ID Application: …"`) and notarize.

### Linux

```sh
apt install build-essential cmake ninja-build libsdl2-dev libfreetype-dev libharfbuzz-dev libpng-dev libjpeg-dev libwebp-dev
cmake -G Ninja -B build
ninja -C build
./build/descry
```

On Windows the build pulls every transitive MinGW DLL next to the exe
via `file(GET_RUNTIME_DEPENDENCIES)` so the build dir is portable —
zip it and run anywhere without an MSYS2 install. The `data/` folder
is *not* copied; the exe loads `data/` from its own directory at
runtime, so put your vault wherever you like and point Descry at it.

The repo ships thin wrappers around the commands above: `build.ps1`
for Windows (MSYS2 MinGW-w64) and `build.sh` for macOS/Linux. Both
configure + build into `build/`; pass `-Run` / `--run` to launch
afterwards.

### macOS notes

- **Retina / HiDPI** renders at native pixel density — glyphs are
  rasterized at the display scale while layout stays in logical points,
  so text is sharp rather than upscaled. Crossing between a Retina and
  a non-Retina display re-rasterizes the fonts automatically.
- **Fonts** default to Menlo and fall back through Apple Symbols,
  PingFang and Apple Color Emoji for symbols / CJK / emoji. A
  `settings.lua` copied from another OS that points at a missing font
  is detected and swapped for the platform default instead of failing
  to start.
- **Cmd is the accelerator.** Every shortcut listed under
  [Keyboard](#keyboard) uses ⌘ here, shown that way in the menus, the
  command palette and the keybindings editor. Cmd+H is the system's
  "hide application" and never reaches an app, so Find & Replace also
  answers to the platform's own ⌥⌘F.
- **Reveal in Finder** uses `open -R`; external links and the log
  folder open via `open`.
- File dialogs use AppleScript (`osascript`); logs and settings live
  under `~/Library/Application Support/fezcode/Descry/`.

---

## Security

Descry treats a note, a vault, an image or an SVG from someone else as
untrusted input:

- **Links** open only for `http`, `https` and `mailto`, after a prompt
  that shows the whole target. `file:`, network paths and custom protocol
  handlers are refused, and no link ever passes through a shell.
- **Images** with a network path (`//host/share`, `\\host\share`) are not
  loaded, so viewing a note cannot make Windows hand your login hash to
  another machine. Remote `http(s)` fetches never send Windows credentials
  or cookies, and can be switched off with `remote_images = false`.
  Decoders refuse images larger than 16384 px a side or 40 Mpx, and SVG
  rendering has hard caps on work so a crafted file cannot hang or exhaust
  the app.
- **Symlinks** inside a vault are followed only when they point back into
  the vault. A vault's leftover `.descry.state` may only reopen that
  vault's own notes.
- **HTML export** keeps a note's inline HTML but adds a strict
  Content-Security-Policy and drops `javascript:`/`data:`/`file:` link
  targets, so an exported page runs no script.
- **Plugins** run in a confined Lua: no processes, no native modules, no
  bytecode, no `debug`. File access (`io.open`, `io.lines`, `os.remove`,
  `os.rename`, `require`, `descry.open`) works only inside the open vault
  and the plugin folder. See [docs/plugins.md](docs/plugins.md#sandbox).
- **Builds** are hardened (ASLR, DEP, stack protector, `_FORTIFY_SOURCE`;
  full RELRO and PIE on Linux), load run-time DLLs only from the app folder
  and System32 on Windows, and every release carries `SHA256SUMS.txt`.
  Release packages bundle all their libraries and are launched on a clean
  machine in CI before they ship.

## Layout

```
src/             - C sources (single-binary)
  main.c         - app loop, UI, every overlay
  buffer.c/h     - the gap-free text buffer + cursor/selection/undo
  markdown.c/h   - md4c wrapper, line/style/wiki/link extraction
  font.c/h       - FreeType+HarfBuzz glyph cache, fallback chain
  icons.c/h      - nanosvg icon raster + SDF pill rasterizer
  lua_host.c/h   - Lua state, plugin loader, action registry, buffer/
                   vault/event bridge for plugins
  vault.c/h      - recursive directory scan + native dialogs
  image.c/h      - image decode -> SDL_Texture cache, animation clock
  anim.c/h       - GIF and WebP, decoded one frame at a time
  svg_extra.c/h  - the <text>/<image>/clipPath nanosvg drops, so
                   README badges render with their labels
  regex.c/h      - in-house regex engine (find/replace)
  mermaid.c/h    - mermaid diagram parse + layout
  graph.c/h      - force-directed wiki-link graph layout
  spell.c/h      - hash-set spell dictionary
  tabs.c/h       - open-file tab list + park/restore
data/            - default vault: sample notes, init.lua, plugins/
vendor/          - lua 5.4, md4c, nanosvg
resources/       - .ico, manifest, descry.rc.in (VERSIONINFO template)
tools/           - sign.ps1, make-dev-cert.ps1, dev-defender-setup.ps1
```

---

## Plugins

A plugin is any `.lua` file under `data/plugins/`. The host exposes a
tiny global table:

```lua
-- data/plugins/hello.lua
descry.register_action("say_hello", function()
    descry.dialog("Hello", "Hello from the plugin system!")
end)

descry.notify("[hello plugin] loaded")
```

After a reload (Ctrl+Alt+P > Reload, or restart), the action shows up
in the command palette with a `Plugin` category chip and can be
invoked by name or bound to a key.

Full reference — every available API call, lifecycle, debugging,
and an honest list of what's *not* exposed yet — lives in
[docs/plugins.md](docs/plugins.md).

---

## Keyboard

A non-exhaustive list. Every binding is editable from `Settings >
Keybindings` and persists to `settings.lua` next to the exe.

**On macOS the accelerator is Cmd, not Ctrl** — read every `Ctrl+…`
below as `⌘…`. The bindings themselves are stored with the portable
`ctrl+` spelling, so a `settings.lua` moves between machines unchanged;
only the physical key differs. Control is left alone for the text
motions the platform reserves it for.

| Action                | Shortcut          |
|-----------------------|-------------------|
| Toggle edit / preview | Ctrl+E            |
| Save                  | Ctrl+S            |
| Save As               | Ctrl+Shift+S      |
| New file              | Ctrl+N            |
| Rename                | F2                |
| Quick switcher        | Ctrl+P            |
| Back / Forward        | Ctrl+[ / Ctrl+]   |
| Go to line            | Ctrl+G            |
| Command palette       | Ctrl+Shift+P      |
| Plugins overlay       | Ctrl+Alt+P        |
| Find                  | Ctrl+F            |
| Find / Replace        | Ctrl+H (Alt+Ctrl+F) |
| Vault search          | Ctrl+Shift+F      |
| Outline               | Ctrl+Shift+O      |
| Backlinks             | Ctrl+Shift+B      |
| Tags                  | Ctrl+Shift+G      |
| Graph view            | Ctrl+Shift+M      |
| Daily note            | Ctrl+D            |
| Toggle sidebar        | Ctrl+B            |
| Bold / Italic / Code  | Ctrl+B (with text selected) / Ctrl+I / Ctrl+` |
| Link                  | Ctrl+K (uses a URL on the clipboard) |
| Move line up / down   | Alt+Up / Alt+Down |
| Duplicate line        | Shift+Alt+Down (Shift+Alt+Up: above) |
| Indent / outdent      | Tab / Shift+Tab (lists and selections) |
| Delete word           | Ctrl+Backspace / Ctrl+Delete (macOS: Option) |
| Delete / select / join line | Ctrl+Shift+K / Ctrl+L / Ctrl+J |
| New line below / above | Alt+Enter / Shift+Alt+Enter |
| Jump by word / paragraph | Ctrl+Left, Right / Ctrl+Up, Down (Shift selects) |
| Start / end of note   | Ctrl+Home / Ctrl+End (Shift selects) |
| Zoom in / out / reset | Ctrl+= / Ctrl+- / Ctrl+0, or Ctrl+wheel |
| Reopen closed tab     | Ctrl+Shift+T      |
| Toggle word wrap      | Alt+Z             |
| Help & Keybindings    | F1                |
| Settings              | Ctrl+, or F10     |

When word wrap is off, long edit-mode lines extend past the viewport;
Shift+wheel pans, or use the horizontal scrollbar that appears at the
bottom of the editor. In preview, a table wider than the pane gets its
own horizontal scrollbar beneath it — drag the thumb, or hover the
table and use Shift+wheel or a horizontal swipe.
View → Wrap Wide Tables (or `table_wrap = true` in settings.lua) wraps
the cells of a wide table instead, so it fits the pane.

---

## Author

[fezcode](mailto:samil.bulbul@gmail.com)

## Application icon

The approved transparent artwork is `resources/icon-master.png`. Run `python resources/make_icon.py` with Python and Pillow to regenerate the PNG sizes, Windows ICO and raster-backed SVG wrapper. Generated assets are committed; normal builds do not require Python.
`src/app_icon.h` embeds the same artwork for the runtime window and title bar.
