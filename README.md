<p align="center">
  <img src="icon.jpg" alt="GitHub browser for Nintendo Switch logo" width="160">
</p>

<h1 align="center">GitHub Browser for Nintendo Switch</h1>

<p align="center">
  Discover recent Nintendo Switch homebrew on GitHub, read formatted READMEs with images, and smartly install release packages (<code>.zip</code>, <code>.nro</code>, <code>.ovl</code>) straight to your microSD card from your console.
</p>

## Screenshots

<p align="center">
  <img src="screenshots/list.jpg" width="32%">
  <img src="screenshots/readme.jpg" width="32%">
  <img src="screenshots/releases.jpg" width="32%">
</p>

<p align="center">
  <b>English</b> | <a href="README.ru.md">Русский</a>
</p>

---

## Features

- **Category Tabs & Global Search**: switch instantly without UI blocking between presets (`All Switch`, `With Releases`, `Games / Ports`, `Overlays`, `Atmosphere`, `Homebrew`) via `L` / `R` or touch, plus an optional global GitHub search mode.
- **Dual UI Themes**: choose between `GitHub Dark` (`#0d1117`) and `Switch Horizon Dark` (`#2d2d2d`) with unified repository cards (language dot, stars, release tag badge, installed state, favorite heart) and crisp 60 FPS hardware-accelerated rendering.
- **QR Code GitHub Sign-In**:
  - Built-in local Wi-Fi QR Phone Bridge (scan the QR code on your Switch with your phone and beam a token in one tap), GitHub OAuth Device Flow (`github.com/login/device`), and manual token entry.
  - Raises your API quota from 60 to **5,000 requests/hr** and unlocks live release version tags directly on feed cards via GraphQL.
- **Smart Package Installer**:
  - Built-in `.zip` inspector & streaming extractor with file preview and automatic Atmosphere/Switch layout detection (`sdmc:/`, `sdmc:/switch/<app>/`, `sdmc:/switch/.overlays/`, automatic outer-folder unwrapping).
  - Smart placement for `.nro` homebrew apps and `.ovl` Tesla/Ultrahand overlays.
  - **Installed Version Tracking**: remembers which release tag you installed and highlights available updates right in the feed and Favorites.
- **Repo Info Header & Enhanced README Viewer**: repository summary card (language, stars, forks, license, topics, installed path, quick release action), GitHub Markdown alerts (`[!NOTE]`, `[!IMPORTANT]`, `[!WARNING]`), and parallel multi-threaded PNG/JPG/WebP image loading.
- **Smart Favorites**: `NEW` update badges persist until you actually open the updated repository.
- **Self-Update**: automatically checks for new `GH Browser` releases on startup and updates your `.nro` in place.

## Controls

| Button | Action |
| --- | --- |
| A | Open / select / install |
| B | Back (on main screen: clear active search filter or refresh feed) |
| Y | Jump to releases of the selected repository |
| X | Search (on repository / favorites screens: add or remove favorite) |
| L / R | Switch category tabs (on subpages: page up / page down) |
| ZL | Cycle sort order (Last updated / Stars / Best match) |
| ZR | Open Favorites |
| - | Settings (GitHub account, UI theme, language, download folder, updates) |
| + | Exit |
| D-pad / Left stick | Up/Down: move focus • Left/Right: page up / page down |
| Right stick / Touchscreen | Smooth & kinetic scrolling, full touch support for tabs, cards, and hints |

## Installation

1. Download `ghbrowser.nro` from the [Releases](../../releases) page.
2. Copy it to `sdmc:/switch/ghbrowser/ghbrowser.nro` (or `sdmc:/switch/ghbrowser.nro`).
3. Launch it from the Homebrew Menu on an Atmosphere-enabled Nintendo Switch.

## Settings & Data

All settings, GitHub token, favorites, search history, and installed package records are stored in `sdmc:/switch/ghbrowser/settings.json`. Runtime logs are written to `sdmc:/ghbrowser_log.txt`.

## Building

Built with [devkitPro](https://devkitpro.org/) (`libnx`, `SDL2`, `SDL2_ttf`, `SDL2_image`, `libwebp`, `curl`, `zlib`). Automated builds and releases are handled by `.github/workflows/build.yml`.

```bash
make -j2
```

## Author

Max Jansen — jansen.max.dev@gmail.com
