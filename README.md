# Gemini100

VST3-Plugin für Windows: **TLA-100A Leveling Amplifier** — Opto-Kompressor im Stil des
Summit Audio / Softube TLA-100A (8x Oversampling, Dual-Stage-Opto-Kompression, Röhren-Sättigung,
Parallel-Mix, externer Sidechain, VU-Meter-Editor). Vollständig in `TLA100A.cpp` implementiert.

## Dateien im Repo

- `TLA100A.cpp` — kompletter Plugin-Code (DSP + Editor + Presets)
- `CMakeLists.txt` — JUCE/CMake-Projekt (`FORMATS VST3`, JUCE 7.0.9 per FetchContent)
- `.github/workflows/build.yml` — GitHub Actions: Windows-x64-VST3-Build + Artefakt-Upload

## Lokaler Build (Windows, x64)

Voraussetzungen: Git, CMake >= 3.15, Visual Studio 2022 (Workload „Desktopentwicklung mit C++“).

```powershell
git clone https://github.com/fredariks-bot/Gemini100.git
cd Gemini100
cmake -B build -A x64
cmake --build build --config Release --target TLA100A_VST3 --parallel
```

Artefakt: `build/TLA100A_artefacts/Release/VST3/TLA-100A Leveling Amplifier.vst3`

Zum Testen in einen VST3-Ordner des DAWs kopieren, z. B.
`C:\Program Files\Common Files\VST3\`.

## CI-Build (Windows)

Bei jedem Push auf `main`/`master` und bei Pull Requests baut GitHub Actions auf
`windows-latest` das VST3 und stellt es als Artefakt `TLA-100A-Windows-VST3` bereit
(siehe `.github/workflows/build.yml`).
