<p align="center">
  <img src="icon.jpg" alt="GitHub browser for Nintendo Switch logo" width="160">
</p>

<h1 align="center">GitHub browser for Nintendo Switch</h1>

<p align="center">
  Find homebrew on GitHub, read READMEs and download release files straight to your microSD card, right from your console.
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

- **Search** GitHub repositories for `Nintendo Switch` plus your own words, sorted by last update (date and time shown for each repository).
- **README viewer** with Markdown formatting and images.
- **Releases**: browse releases, read release notes and download files to the SD card with a progress screen.
- **Endless list**: more repositories load automatically when you reach the end (button, d-pad or swipe).
- **Favorites**: save repositories and open them quickly later.
- **Search history** of the last 20 queries.
- **Touch support** with kinetic scrolling, page up/down buttons and a scrollbar.
- **Two languages**: Russian and English. The default follows the console language and can be changed in settings.
- **Settings** saved to the SD card, including the default download folder with a folder picker.

## Controls

| Button | Action |
| --- | --- |
| A | Open / download |
| B | Back (on the main screen: refresh and reset search) |
| X | Search (on a repository screen: add or remove favorite) |
| Y | Releases of the selected repository |
| ZR | Favorites |
| - | Settings |
| + | Exit |
| D-pad / left stick up and down | Move selection |
| D-pad / left stick left and right, L, R | Page up / page down |
| Right stick | Smooth scrolling |

## Installation

1. Download `ghbrowser.nro` from the [Releases](../../releases) page or from the latest GitHub Actions run.
2. Copy it to `sdmc:/switch/` on your microSD card.
3. Launch it from the Homebrew Menu (hold **R** while starting a game or press the album button, depending on your setup).

The console needs an internet connection.

## Settings and data

Everything is stored in `sdmc:/switch/ghbrowser/settings.json`: language, download folder, search history and favorites. A log is written to `sdmc:/ghbrowser_log.txt`.

Files are saved to `sdmc:/switch` by default. You can pick any folder in the settings.

## Limitations

- The app uses the public GitHub API without a token, so requests are rate limited. If you see an error such as HTTP 403, wait a minute and try again.
- Search shows up to 1000 results per query (a GitHub limit).
- Downloading and running homebrew is done at your own risk.

## Building

The project is built with [devkitPro](https://devkitpro.org/) (libnx, SDL2, SDL2_ttf, SDL2_image, curl). A ready build is produced by the GitHub Actions workflow in `.github/workflows/build.yml`.

Locally, with devkitPro installed:

```
make
```

## Author

Max Jansen, jansen.max.dev@gmail.com
