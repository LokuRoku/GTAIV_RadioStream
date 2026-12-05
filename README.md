# RadioStream for GTA IV (experimental)

An experimental ASI mod for **GTA IV Complete Edition 1.2.0.59**. It decodes an internet radio stream with BASS and replaces Independence FM / User Music PCM samples before GTA IV plays them. Playback remains on the game's native radio audio path (including its volume and spatial effects). **F10** opens a station-selection window; stations come from `RadioStream.ini`.

> **Testing status:** The mod is not yet stable. Audio may jump after pauses, reader changes, stream reconnections or station switches. The window is a separate Windows window, not an in-game Direct3D overlay; use windowed/borderless mode if it does not appear in exclusive fullscreen.

## Requirements

- GTA IV Complete Edition 1.2.0.59 and a working ASI loader (initial tests used FusionFix and `dinput8.dll`).
- 32-bit compatible `bass.dll`; for HLS stations, compatible 32-bit `basshls.dll` and `bass_aac.dll`.
- For `TwitchLive` stations: `yt-dlp.exe` alongside the ASI.
- Local MP3 files in GTA IV's `Documents\Rockstar Games\GTA IV\User Music` folder; the mod replaces PCM from those reader instances. Keep existing User Music files available.

**Dependencies are not included.** Obtain them from their respective official projects and check their distribution terms. Do not load a second RadioStream/RadioStreamNative ASI at the same time: multiple hooks can conflict or double the audio.

## Build (MSVC, x86)

Open **x86 Native Tools Command Prompt for VS** in the directory containing `RadioStream.cpp` and run:

```bat
cl /nologo /std:c++17 /EHsc /O2 /LD RadioStream.cpp /link User32.lib /OUT:RadioStream.asi
```

The source also contains an MSVC `#pragma comment` for User32; the explicit library makes the command self-contained. **Do not build x64.**

## Install

1. Copy `RadioStream.asi` into an ASI-loaded directory, for example `GTAIV\plugins\RadioStream\` if your loader scans it.
2. Copy `RadioStream.example.ini` to **`RadioStream.ini`** alongside the ASI. Put the BASS dependencies there as well; retain your existing compatible `bass.dll` location if it already works.
3. Adjust `[RadioStream] ActiveSource` and `[Source.<key>]` sections. Start the game, select Independence FM / User Music, and press **F10** to open/close the station window. Select a station and click **Connect** (or double-click the station).
4. The log is written beside the ASI as **`RadioStream.log`**. It can include Windows usernames and local file paths: redact before posting publicly.

The menu reads stations at ASI startup; restart GTA IV after editing the station list. Selecting a station updates `ActiveSource` in the local INI. `Enabled=0` or an empty `URL` excludes that station from the menu. `Volume` accepts 0.0–4.0; values above 1.0 can clip audio. `Type=Direct` is for direct MP3/AAC streams; `Type=HLS` for HLS playlists; `Type=TwitchLive` resolves a Twitch channel with yt-dlp. Reconnecting/switching may take time and the game can play previously queued samples briefly.

Station `Name` values can be in UTF-8 or the Windows system code page; the menu converts them for Unicode controls. The Windows INI API may interpret UTF-8 INI text differently on some Windows setups: if names display incorrectly, use an INI saved in your system ANSI code page or report the encoding and Windows locale.

## Known limitations

- Paused/old User Music readers can fall behind the bounded 30-second PCM buffer and jump forward on resumption.
- Some HLS sources may stall/reconnect; switch requests can be delayed while a blocking network read is in progress.
- This is not an official Rockstar Games product or affiliated with the game, station owners, or BASS developers.

## License

No open-source license has been selected yet. The repository being public does **not** by itself grant permission to redistribute or modify its contents. Choose and add a `LICENSE` file before inviting contributions or reuse.
