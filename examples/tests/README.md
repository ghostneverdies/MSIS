# MSIS tests

Run `compiler\build.bat` first, then `build.bat` here. Installers go to `out\`.
`build.bat download-*` builds only the matching tests. Download tests need internet when you install them.

| Test | What to check |
|---|---|
| `basic` | Mica, license, two files and a folder. |
| `admin` | Requires administrator rights. |
| `dual` | Choose "Just me" or "Everyone". |
| `tasks` | Acrylic, optional tasks, shortcuts and registry. |
| `run` | Commands during install, after install and on uninstall. |
| `style-mica` | Mica backdrop, subtle wallpaper tint. |
| `style-mica-alt` | Mica Alt backdrop, a stronger tint than Mica. |
| `style-acrylic` | Acrylic backdrop, blurs what is behind the window. |
| `style-acrylic-dark` | Acrylic with `BackdropTint=65`: darker and easier to read than the default 35. |
| `theme-dark` | `Theme=dark`: always dark. |
| `theme-light` | `Theme=light`: always light. |
| `theme-system` | `Theme=system`: follows Windows. Switch Windows between light and dark while setup is open. |
| `theme-light-acrylic` | Light theme with acrylic. |
| `style-none` | No backdrop, plain solid background. |
| `layout-no-sidebar-mica` | No sidebar or step list; app info at the top right. |
| `layout-no-sidebar-acrylic` | No sidebar over Acrylic. |
| `layout-no-close-button` | Close button is disabled. |
| `layout-no-dir-page` | The install location page is skipped. |
| `files-tree` | Copies a folder with subfolders and creates an empty logs folder. |
| `silent` | Installs with no window (build.bat passes --silent). |
| `flow-default` | No `[Pages]`: install-for, welcome, license, options, location, install, finish (dual install). |
| `flow-full` | The explicit flow from `sample.msis`: install-for, welcome, license, options, install, finish. Finish has two checkboxes. |
| `pages-reordered` | License before welcome, no location page. |
| `pages-multi-license` | Two license pages, each needs its own accept box. Scroll the text with the wheel: it should glide and keep gliding after a quick flick. |
| `pages-info` | Two read-only text pages, one from a file and one written in the script. |
| `pages-many-steps` | 14 steps: the sidebar list must scroll by itself so the current step stays visible. |
| `pages-no-sidebar` | Custom pages with the sidebar removed. |
| `pages-split-progress` | The install moves through three progress pages: files, downloads (44 MB), commands. |
| `finish-options` | Finish page checkboxes. Notepad starts ticked, the other starts empty. Tick, then press Close. |
| `messages-custom` | All wizard text changed ("Cooking ..."), including the Back/Cancel/Close buttons and sidebar names. |
| `style-checkbox` | Animated checkboxes on the options page (the default). |
| `style-toggle` | Animated toggles on the options page. |
| `download-file` | Downloads one file, verifies SHA-256 and keeps it in the install folder. |
| `download-extract` | Downloads a 2 MB zip, verifies it and extracts it to tool\. |
| `download-large` | Downloads 44 MB to show progress and speed; try Cancel midway. |
| `download-optional` | A missing file is ignored and the install still succeeds. |
| `fail-checksum` | EXPECTED TO FAIL: wrong SHA-256, so setup shows the error page and rolls back. |
| `fail-command` | EXPECTED TO FAIL: a command exits with code 1, so setup rolls back. |

## Scripts that must not compile

`errors.bat` runs the compiler on every script in `errors\`. Each one is wrong on purpose (a title that is too long,
a misspelled directive, pages in the wrong order, ...). It passes when the compiler refuses the script. Read the
messages too: each should show the line, say what is wrong and what to do. `errors.bat title-*` runs only the matching ones.

## Things to look at in every installer

- The title bar shows nothing but the window buttons.
- The accent colour border appears while the window is active (if "Show accent color on title bars and window borders" is on in Windows).
- Checkboxes and toggles animate when clicked.
