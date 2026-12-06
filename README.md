<img width="1000" height="1000" alt="463010" src="https://github.com/user-attachments/assets/2ae80fcd-7c2c-4d3a-af21-26f4d81fd74e" />
# AO3 3DS

An unofficial, feature-rich **Archive of Our Own (AO3)** reader homebrew for the **Nintendo 3DS** family, built natively with `libctru` and `citro2d`—featuring **Chocko**, an interactive mascot guide!

> **Disclaimer:** This is an unofficial fan-made homebrew application and is not affiliated with, endorsed by, or connected to Archive of Our Own (AO3) or the Organization for Transformative Works (OTW).

---

## Features

- **Browse & Search AO3:** Search by **Tags**, **Work Name**, **Author**, or **Browse Fandoms**, with quick filters (**Completed Only**, sort by **Date Updated / Kudos / Word Count / Hits**) and **Recent Searches** history.
- **Offline Library & Bookmarks:** Save stories locally to your SD card for offline reading, bookmark favorites, and pick up right where you left off with **Continue Reading**.
- **Flexible Reader:**
  - Switch between **Top Screen** and **Bottom Screen** reading.
  - **Sideways Book Mode:** Hold your 3DS vertically like a real book.
  - **Night Dimmer (`Off` / `25%` / `50%` / `70%`):** Comfortable late-night reading in dark rooms (toggle in Settings or press `SELECT` in the reader).
  - Chapter progress bar (`%`) and quick **Next Chapter** advance at the end of chapters.
- **Deep Customization:**
  - **Custom Fonts:** Drop `.bcfnt` fonts into `sdmc:/3ds/ao3/fonts/` and set separate Menu and Reader fonts.
  - **Custom Background Music:** Drop `.mp3` tracks into `sdmc:/3ds/ao3/music/` with shuffle and auto-start support.
  - **Custom Color Themes:** Customize every UI color on-device and export/import `.json` palettes in `sdmc:/3ds/ao3/themes/`.
- **English & Español Support:** Full UI and dialogue translation toggle in Settings (`Language / Idioma`).
- **Interactive Mascot (Chocko):** Includes an interactive tutorial on first launch, an on-device **Q&A with Chocko** in Settings, and hidden **amiibo** Easter eggs on the 3DS NFC scanner!

---

## Installation

1. Download **`ao3-3ds.3dsx`** from the **[Releases](https://github.com)** page.
2. Copy `ao3-3ds.3dsx` into the `sdmc:/3ds/` folder on your Nintendo 3DS SD card.
3. Launch **Homebrew Launcher** on your 3DS and open **AO3 3DS**.
   - On first boot, the app automatically creates `sdmc:/3ds/ao3/` and launches Chocko's walkthrough.

---

## Custom Content Folders (`sdmc:/3ds/ao3/`)

| Folder | Supported Format | Purpose |
| :--- | :--- | :--- |
| `sdmc:/3ds/ao3/music/` | `.mp3` | Custom background music tracks |
| `sdmc:/3ds/ao3/fonts/` | `.bcfnt` | Custom Menu & Reader fonts |
| `sdmc:/3ds/ao3/themes/` | `.json` | Exported / imported UI color themes |
| `sdmc:/3ds/ao3/saved/` | `.txt` / `.html` | Offline downloaded works |

---

## Controls

- **D-Pad / Circle Pad / Touch Screen:** Navigate menus, scroll chapters, and tap buttons.
- **A / B:** Select / Back.
- **L / R:** Previous / Next chapter in the reader.
- **SELECT (in Reader):** Cycle **Night Dimmer** brightness.
- **START:** Exit application.

---

## Building from Source

Requires [devkitPro](https://devkitpro.org) (`devkitARM`, `libctru`, `citro2d`, `citro3d`, `tex3ds`, `3dsxtool`, `libcurl`, `mbedtls`, `mpg123`, `zlib`).

```bash
tex3ds -i gfx/sprites.t3s -o romfs/gfx/sprites.t3x
make
```

## Credits & AI Transparency

- **Original Art, Mascot & Audio (100% Human-Made):** Chocko's character design, all sprite expressions, UI icons/banners, and audio/sound design were created by me without AI.
- **Concept, UX Direction & Testing:** App design, features, bilingual Spanish localization review, and real-hardware 3DS testing by **bird-eat**.
- **Code Assistance:** AI tools (Claude & Gemini) were used to assist with writing, debugging, and optimizing the C (`libctru` / `citro2d` / `libcurl`) codebase and GitHub Actions build workflow.

