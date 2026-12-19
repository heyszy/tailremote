<div align="center">

<br />

<img src="../assets/logo.png" width="88" height="88" alt="TailRemote" />

# TailRemote

**Der schnellste Remote-Desktop. Nativer 0,5-MB-Host (macOS · Windows · Omarchy) über Tailscale & LAN.**

**[Native Apps für iPad, Android & Steam · TestFlight beitreten →](https://tailremote.com/de/apps)**

**[Website](https://tailremote.com/de)** &nbsp;·&nbsp; **[Docs](https://tailremote.com/de/docs)** &nbsp;·&nbsp; **[#1 Benchmark](https://tailremote.com/blog/fastest-remote-desktop-benchmark)** &nbsp;·&nbsp; **[Mac-Benchmark](https://tailremote.com/blog/best-remote-desktop-for-mac-benchmark)** &nbsp;·&nbsp; **[SKILL.md](../../SKILL.md)** &nbsp;·&nbsp; **[Unterstützen](https://buymeacoffee.com/lewisorton)**

<sub>
<a href="../../README.md">English</a> ·
<a href="README.zh-CN.md">简体中文</a> ·
<a href="README.zh-TW.md">繁體中文</a> ·
<a href="README.ja.md">日本語</a> ·
<a href="README.ko.md">한국어</a> ·
<b>Deutsch</b> ·
<a href="README.fr.md">Français</a> ·
<a href="README.es.md">Español</a> ·
<a href="README.pt.md">Português</a>
</sub>

<br /><br />

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="../assets/hero-dark.svg" />
  <source media="(prefers-color-scheme: light)" srcset="../assets/hero-light.svg" />
  <img src="../assets/hero-dark.svg" width="900" alt="TailRemote: nativer Host unter 0,5 MB für macOS, Windows und Omarchy (Arch Linux · Hyprland), streamt 120fps Hardware-HEVC per P2P WebRTC in jeden Browser" />
</picture>

</div>

<br />

> Jeder moderne Browser dekodiert bereits Hardware-HEVC über WebRTC. Deine Geräte teilen sich bereits einen verschlüsselten WireGuard-Tunnel. Dennoch verlangen Remote-Desktop-Tools immer noch 100 MB große Electron-Clients, Cloud-Konten und Drittanbieter-Relays.
>
> **TailRemote ist der fehlende native 0,5-MB-Host.** Installiere ihn auf macOS, Windows oder Omarchy (Arch Linux · Hyprland), öffne einen Link oder scanne den QR-Code auf einem Computer, iPad oder Smartphone, und dein Bildschirm ist sofort da - mit bis zu 120fps, Peer-to-Peer.

<br />

## Schnellstart

Lass es von deinem KI-Agenten installieren:

```text
Lies https://tailremote.com/SKILL.md und installiere TailRemote auf diesem Rechner.
```

Oder auf dem traditionellen Weg:

| Plattform | Voraussetzungen | Direkter Download |
| :--- | :--- | :--- |
| **macOS** | macOS 13.0+ (Apple Silicon) | [TailRemote-arm64.dmg](https://github.com/LewisOrton/tailremote/releases/latest/download/TailRemote-arm64.dmg) (0,54 MB) · [R2-Mirror](https://dl.tailremote.com/releases/latest/TailRemote-arm64.dmg) |
| **Windows** | Windows 10 / 11 (x64) | [TailRemote-windows-x64-setup.exe](https://github.com/LewisOrton/tailremote/releases/latest/download/TailRemote-windows-x64-setup.exe) (0,52 MB) · [Portable .zip](https://github.com/LewisOrton/tailremote/releases/latest/download/TailRemote-windows-x64.zip) · [R2-Mirror](https://dl.tailremote.com/releases/latest/TailRemote-windows-x64-setup.exe) |
| **Omarchy** | Arch Linux · Hyprland (x86_64) | [Arch `.pkg.tar.zst`](https://github.com/LewisOrton/tailremote/releases/latest) (272 KB) · `pacman -U tailremote-*.pkg.tar.zst` |

1. **Host installieren** - unter macOS **TailRemote.app** in `/Applications` ziehen und **Bildschirmaufnahme** sowie **Bedienungshilfen** erlauben; unter Windows das Installationsprogramm ausführen (siehe [windows/README.md](../../windows/README.md)); unter Omarchy (Arch Linux · Hyprland) das `.pkg.tar.zst`-Paket per `sudo pacman -U tailremote-*.pkg.tar.zst` installieren und den Benutzerdienst mit `systemctl --user enable --now tailremote-host.service` aktivieren.
2. **HTTPS-Zertifikate** („HTTPS Certificates“) in deiner [Tailscale Admin Console](https://login.tailscale.com/admin/dns) aktivieren - oder TailRemote in den **LAN / VPN**-Modus für lokale Netze, Headscale, NetBird, ZeroTier oder eigenes WireGuard schalten.
3. **Verbinden:** Öffne `https://<your-machine>.ts.net:7443` im Browser oder scanne den QR-Code in TailRemote - ohne TailRemote-Viewer-App (im Tailscale-Modus muss das Gerät im Tailnet sein; im LAN-/VPN-Modus direkt öffnen).

> **Restriktive Tailscale-Grants / Firewalls:** Die Web-UI nutzt `tcp:7443`, während WebRTC-Medien dynamisches Peer-to-Peer-UDP (`udp:*`) verwenden. Erlaube beides vom Viewer zum Host, damit ICE nicht bei `checking` hängen bleibt.

<br />

## Vergleich

| | **TailRemote** | TeamViewer / AnyDesk | RustDesk | Parsec | Moonlight + Sunshine |
| :--- | :---: | :---: | :---: | :---: | :---: |
| **Browser-Viewer (keine Client-App)** | **Ja (jeder Browser)** | Web (Konto / Cloud) | Web (Pro / Vorschau) | Nein | Nein |
| **Host-Paketgröße** | **0,54 MB** macOS / **0,52 MB** Win / **272 KB** Omarchy | ~100-200 MB+ | ~20-40 MB | ~25-70 MB | ~40-100+ MB |
| **Kein Cloud-Relay & keine Paywall** | **Ja** (AGPL-3.0, Tailscale / LAN) | Nein (Abo / Popups) | Self-Host oder Relay | Konto / Warp kostenpflichtig | **Ja** (LAN / VPN) |
| **Hardware-HEVC bis 120fps** | **Ja** | Nein (Office-FPS) | Teilweise | **Ja** | **Ja** |
| **Virtueller Bildschirm + Bildschirm anpassen** | **Ja** (nativ / 1-Klick-VDD) | Begrenzt / kostenpflichtig | Manuell | Kostenpflichtig (Warp) | Manuell |
| **Fernentsperrung (Sperrbildschirm / UAC)** | **Ja** (nativer Dienst) | **Ja** | **Ja** | Eingeschränkt | **Ja** |
| **Agent-taugliche CLI + `SKILL.md`** | **Ja** | Nein | Nein | Nein | Nein |
| **Ad-hoc-Support für Laien** | Nein (Tailscale oder LAN/VPN nötig) | **Ja** | **Ja** | Konto nötig | Nein (LAN / VPN) |
| **Linux-Host** | **Ja** (Omarchy · Arch / Hyprland) | **Ja** | **Ja** | Nur Client | **Ja** |
| **HDR / 4:4:4 / Gamepad-Streaming** | Nein (4:2:0-SDR-Desktop-Fokus) | Nein | Nein | **Ja** (4:4:4 kostenpflichtig) | **Ja** |

<br />

## Unter der Haube

<div align="center">
<picture>
  <source media="(prefers-color-scheme: dark)" srcset="../assets/arch-dark.svg" />
  <source media="(prefers-color-scheme: light)" srcset="../assets/arch-light.svg" />
  <img src="../assets/arch-dark.svg" width="900" alt="TailRemote Zero-Relay-P2P-Architektur: Jeder Browser verbindet sich direkt per WebRTC DTLS/SRTP über Tailscale WireGuard oder LAN mit dem macOS-, Windows- oder Omarchy-Host ohne Cloud-Server" />
</picture>
<br /><br />
<picture>
  <source media="(prefers-color-scheme: dark)" srcset="../assets/stack-dark.svg" />
  <source media="(prefers-color-scheme: light)" srcset="../assets/stack-light.svg" />
  <img src="../assets/stack-dark.svg" width="900" alt="TailRemote nativer Stack ohne Framework: ScreenCaptureKit, DXGI und Hyprland, VideoToolbox, NVENC/AMF/QSV und VA-API Hardware-HEVC sowie eigenes TailRTC ohne Electron oder Qt" />
</picture>
</div>

<br />

- **Eigene reine C-WebRTC-Engine (`TailRTC`)** - Ersetzt Googles mehrere MB großes `libwebrtc` durch einen schlanken C11-Stack ([`tailrtc/`](../../tailrtc/README.md)) mit Hardware-HEVC/H.264-Video (`VideoToolbox`, NVENC, AMF, QuickSync, VA-API), Opus-Audio (Apple `AudioToolbox` auf macOS, integriertes `TailOpus` auf Windows & Linux), Überlastkontrolle und Datenkanälen. Verkleinert die signierte macOS `.dmg` auf **`0,54 MB`**.
- **Native Hosts ohne Frameworks** - Direkt gegen OS-APIs geschrieben: reines AppKit + `Network.framework` auf macOS, reines Win32/Direct2D + Winsock2 auf Windows (`0,52 MB` Installer) sowie eine native C11-Wayland-Hub-UI, PipeWire-Audio, Wayland-Eingabe/Zwischenablage, automatisches Display-Aufwecken & Ruhezustandssperre und Wake-on-LAN auf Omarchy (`Arch Linux · Hyprland`, `272 KB` `.pkg.tar.zst`-Paket). Kein WebView, kein FFmpeg, keine externen DLLs.
- **Für Desktop und Touch gebaut** - Öffnet auf macOS und Windows rahmenlose Desktop-Fenster bzw. auf Omarchy die native Wayland-Hub-UI; auf Smartphones und Tablets bietet TailRemote einen flüssigen lokalen Cursor, schwebende Touch-Steuerung mit einhändigem Halten-und-Ziehen, OS-abhängige Modifikatortasten (`⌘ ⌃ ⌥ ⇧` / `Ctrl Win Alt`), die Stream-Modi **`Maxxing`** / **`Datensparmodus`** sowie 3-Zonen-Drag-and-Drop (**Downloads**, **Desktop**, **Zwischenablage**).
- **Virtuelle Bildschirme & Fernentsperrung** - Native HiDPI-Retina-Bildschirme auf Headless-Macs, 1-Klick-Installation des Open-Source-VDD auf Windows mit SHA-256-Prüfung, Headless-Bildschirme unter Hyprland (`--headless`) auf Omarchy sowie ein winziger lokaler `SMAppService`-LaunchDaemon / Windows-Dienst für Sperrbildschirm- und UAC-Eingaben.

<br />

## CLI & KI-Agenten

macOS, Windows und Omarchy liefern eine `tailremote`-CLI mit klarer Klartext-Ausgabe für Menschen und KI-Agenten mit (Details in [SKILL.md](../../SKILL.md)):

```sh
tailremote start                                           # Host lautlos starten & URL ausgeben (Omarchy: tailremote up)
tailremote status                                          # URL, Displays, Berechtigungen, Sitzungen & Peers
tailremote wake <peer|mac>                                 # Schlafenden Peer per LAN oder Tailnet-Relay wecken (macOS / Windows)
tailremote display add --width 1920 --height 1080 --hidpi  # 2x HiDPI virtuelles Display anlegen (macOS)
tailremote stop                                            # Host stoppen (Omarchy: systemctl --user stop tailremote-host.service)
```

<details>
<summary><b>Aus dem Quellcode bauen &amp; Entwicklung</b></summary>

<br />

```sh
# macOS (Swift 5.10+ / Xcode Command Line Tools)
./macos/install.sh
open ~/Applications/TailRemote.app

# Windows (CMake 3.24+ / Visual Studio 2022 Build Tools)
.\windows\build.ps1 -Architecture x64

# Omarchy / Arch Linux (CMake + Ninja + Wayland + PipeWire)
./tailrtc/scripts/build_mbedtls_min.sh
cmake -S linux -B linux/build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build linux/build
```

Anleitungen für Apple-Notarisierung (`macos/release.sh`), Benchmarks und E2E-Tests findest du in **[docs/DEVELOPMENT.md](../DEVELOPMENT.md)**.

</details>

<br />

## Philosophie

Als Nächstes folgt eine breitere Linux-Desktop-Unterstützung über Omarchy / Hyprland hinaus.

TailRemote ist ein **meinungsstarkes Open-Source-Projekt** (ohne externe Code-Beiträge), das im Clean-Room-Ansatz gepflegt wird; externe Pull Requests sowie vorgeschlagene Code-Patches oder Implementierungen werden weder benötigt noch angenommen (externe PRs werden automatisch geschlossen). Wirklich hilfreich ist ein [Issue](https://github.com/LewisOrton/tailremote/issues) mit klaren Fehlerberichten samt Reproduktionsschritten, Testfällen, Diagnosedaten aus der Praxis (einschließlich `tailremote status`) oder Feature- und Design-Ideen.

<br />

## Unterstützen

Wenn TailRemote dir ein kostenpflichtiges Remote-Desktop-Abo erspart hat, unterstütze gerne die Weiterentwicklung:

[![Buy Me a Coffee](https://img.shields.io/badge/Buy%20Me%20a%20Coffee-Support%20TailRemote-FFDD00?style=for-the-badge&logo=buy-me-a-coffee&logoColor=000000)](https://buymeacoffee.com/lewisorton)

---

<div align="center">

<sub>
Lizenziert unter <a href="../../LICENSE">AGPL-3.0</a> · <a href="../../SECURITY.md">Sicherheit</a> · <a href="../../THIRD_PARTY_LICENSES.md">Drittanbieter-Lizenzen</a><br />
Entwickelt von <a href="https://lewiso.com/about">Lewis Orton</a> · <a href="https://buymeacoffee.com/lewisorton">Unterstützen</a>
</sub>

</div>
