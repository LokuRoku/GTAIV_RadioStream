# RadioStream for GTA IV

An ASI mod for **GTA IV Complete Edition 1.2.0.59**. It decodes an internet radio stream with BASS and replaces Independence FM / User Music PCM samples before GTA IV plays them. Playback remains on the game's native radio audio path (including its volume and spatial effects). **F10** opens the in-game station menu; stations come from `RadioStream.ini`.

## Requirements

- GTA IV Complete Edition 1.2.0.59 and a working ASI loader (initial tests used FusionFix and `dinput8.dll`).
- 32-bit compatible `bass.dll`; for HLS stations, compatible 32-bit `basshls.dll` and `bass_aac.dll`.
- TwitchLive resolves public live streams directly. An optional yt-dlp.exe alongside the ASI is used when the built-in resolver cannot get a playlist. FFmpeg is the fallback when BASS cannot decode a Twitch playlist. Place ffmpeg.exe alongside the ASI or make it available on PATH.
- Local MP3 files in GTA IV's `Documents\Rockstar Games\GTA IV\User Music` folder; the mod replaces PCM from those reader instances. Keep existing User Music files available.

**Dependencies are not included.** Obtain them from their respective official projects and check their distribution terms. Do not load a second RadioStream/RadioStreamNative ASI at the same time: multiple hooks can conflict or double the audio.

## Build (MSVC, x86)

Open **x86 Native Tools Command Prompt for VS** in the directory containing `RadioStream.cpp` and run:

```bat
cl /nologo /std:c++17 /EHsc /O2 /LD RadioStream.cpp /link /OUT:RadioStream.asi
```

The source links User32 and Gdi32 through MSVC pragmas. **Do not build x64.**

## Install

1. Copy `RadioStream.asi` into an ASI-loaded directory, for example `GTAIV\plugins\RadioStream\` if your loader scans it.
2. Copy `RadioStream.example.ini` to **`RadioStream.ini`** alongside the ASI. Put the BASS dependencies there as well; retain your existing compatible `bass.dll` location if it already works.
3. Adjust `[RadioStream] ActiveSource` and `[Source.<key>]` sections. Start the game, select Independence FM / User Music, and press **F10** to open the station menu over the game. Use **Up/Down** or the mouse wheel to browse, **Page Up/Page Down** to move a page, **Enter** to tune in, and **F10** or **Esc** to close.

While the menu is open, it captures the game’s keyboard and mouse controls. Escape closes the radio menu first.

The menu reads stations at ASI startup; restart GTA IV after editing the station list. Selecting a station updates `ActiveSource` in the local INI. `Enabled=0` or an empty `URL` excludes that station from the menu. `Volume` accepts 0.0вЂ“4.0; values above 1.0 can clip audio. `Type=Direct` is for direct MP3/AAC streams; `Type=HLS` for HLS playlists; `Type=TwitchLive` resolves a public Twitch live channel. Reconnecting/switching may take time and the game can play previously queued samples briefly.

TwitchLive defaults to Normalize=1. It raises quiet programme audio by up to 12 dB after applying Volume and limits peaks. Set Normalize=0 for fixed gain. Other source types use fixed gain by default.

Station `Name` values can be in UTF-8 or the Windows system code page; the menu draws the labels as Unicode. The Windows INI API may interpret UTF-8 INI text differently on some Windows setups: if names display incorrectly, use an INI saved in your system ANSI code page or report the encoding and Windows locale.

## Pause recovery and known limitations

- On resuming from the pause menu, RadioStream advances Independence FM toward the current stream position. Short gaps under 250 ms continue from the buffered position when possible. Larger jumps use a 120 ms transition.
- On the verified Steam 1.2.0.59 executable, the mod can also replace queued PCM with fresh audio at the software mixer's copy stage. It enables this path when it identifies a matching 48 kHz Independence FM voice. Other builds or mixer paths can still briefly play audio queued before the pause.
- Playback starts or resumes after a two-second PCM buffer is available. If the buffer runs out, the mod fades to silence while it refills.
- Some HLS sources may stall/reconnect; switch requests can be delayed while a blocking network read is in progress.
- This is not an official Rockstar Games product or affiliated with the game, station owners, or BASS developers.
