# RadioStream for GTA IV

An ASI mod for **GTA IV Complete Edition 1.2.0.59**. It decodes an internet radio stream with BASS and replaces Independence FM / User Music PCM samples before GTA IV plays them. Playback remains on the game's native radio audio path (including its volume and spatial effects). **F10** opens the in-game station menu; stations come from `RadioStream.ini`.

## Requirements

- GTA IV Complete Edition 1.2.0.59 and a working ASI loader (initial tests used FusionFix and `dinput8.dll`).
- The experimental F10 menu requires the matching `RadioStreamControls.net.dll` and a working Complete Edition ScriptHookDotNet installation (built against 1.7.1.8). Without the script, playback uses the INI station and the menu stays closed.
- 32-bit compatible `bass.dll`; for HLS stations, compatible 32-bit `basshls.dll` and `bass_aac.dll`.
- TwitchLive resolves public live streams directly. An optional yt-dlp.exe alongside the ASI is used when the built-in resolver cannot get a playlist. FFmpeg is the fallback when BASS cannot decode a Twitch playlist. Place ffmpeg.exe alongside the ASI. Both helpers must be regular files in that directory. The mod does not search PATH.
- Use trusted station URLs and keep the plugin directory writable only by trusted users. Station URLs require HTTPS by default. To enable legacy HTTP stations, set `AllowHttp=1` under `[RadioStream]`. HTTP streams can be altered in transit. URLs with credentials are rejected. Percent-encode spaces and non-ASCII characters.
- Resolved Twitch playlist URLs require HTTPS on port 443 under `ttvnw.net`, `twitch.tv`, `twitchcdn.net` or `live-video.net`. Other CDN domains will be rejected. This domain list does not apply to your Direct or HLS stations. The FFmpeg fallback requests certificate verification and limits input protocols to HTTPS, TLS, TCP and crypto. Initial URL checks do not validate every redirect or nested playlist handled by decoders. They do not isolate decoders or restrict connections to public IP addresses.
- With a compatible BASS version the mod requests cancellation when switching stations or after 30 seconds spent opening a stream. A new selection can start while a previous decoder is still busy. After 35 seconds without playable audio, a spare worker can retry once. Press Enter on a buffering station to retry manually. The ASI stays loaded for the lifetime of the game. Exit the game before updating it.
- Local MP3 files in GTA IV's `Documents\Rockstar Games\GTA IV\User Music` folder; the mod replaces PCM from those reader instances. Keep existing User Music files available.

**Dependencies are not included.** Obtain them from their respective official projects and check their distribution terms. Do not load a second RadioStream/RadioStreamNative ASI at the same time: multiple hooks can conflict or double the audio.

## Build (MSVC, x86)

Open **x86 Native Tools Command Prompt for VS** in the directory containing `RadioStream.cpp` and run:

```bat
cl /nologo /std:c++17 /EHsc /O2 /GS /guard:cf /LD RadioStream.cpp /link /DYNAMICBASE /NXCOMPAT /GUARD:CF /OUT:RadioStream.asi
```

The source links User32 and Gdi32 through MSVC pragmas. **Do not build x64.**

To build the menu script, set `GTAIV` to the game directory and run:

```bat
"%WINDIR%\Microsoft.NET\Framework\v4.0.30319\csc.exe" /target:library /platform:x86 /optimize+ /out:RadioStreamControls.net.dll /reference:"%GTAIV%\ScriptHookDotNet.asi" RadioStreamControls.cs
```

## Install

1. Copy `RadioStream.asi` into an ASI-loaded directory, for example `GTAIV\plugins\RadioStream\` if your loader scans it.
   Copy `RadioStreamControls.net.dll` into `GTAIV\scripts\` for the F10 menu.
2. Copy `RadioStream.example.ini` to **`RadioStream.ini`** alongside the ASI. Put the BASS dependencies there as well; retain your existing compatible `bass.dll` location if it already works.
3. Adjust `[RadioStream] ActiveSource` and `[Source.<key>]` sections. Start the game, select Independence FM / User Music, and press **F10** to open the station menu over the game. Use **Up/Down** or the mouse wheel to browse, **Page Up/Page Down** to move a page, **Enter** to tune in, and **F10** or **Esc** to close.

The menu reads keys from the foreground game window and accepts mouse wheel input from GTA IV or the window. While the panel is drawn, the script blocks weapon switching and the pause menu. On Steam 1.2.0.59 it requests temporary phone suppression while the menu has focus and no call is ongoing. The footer shows Up / Down when GTA confirms the request. Otherwise use **[** and **]** or the wheel. RadioStream does not hook DirectInput or bind controller buttons. You can walk, drive and move the camera while choosing a station. Close the menu before reloading scripts. The menu is intended for single-player gameplay.

The menu reads stations at ASI startup. Restart GTA IV after editing the station list. Selecting a station updates `ActiveSource` in the local INI. `Enabled=0` or an empty `URL` excludes that station from the menu. `Volume` accepts values from 0.0 to 4.0. Values above 1.0 can clip audio. Use `Type=Direct` for direct MP3/AAC streams, `Type=HLS` for HLS playlists and `Type=TwitchLive` for public Twitch live channels. Switching may take time and the game can briefly play previously queued samples.

TwitchLive defaults to Normalize=1. It raises quiet programme audio by up to 12 dB after applying Volume and limits peaks. Set Normalize=0 for fixed gain. Other source types use fixed gain by default.

Station `Name` values can be in UTF-8 or the Windows system code page; the menu draws the labels as Unicode. The Windows INI API may interpret UTF-8 INI text differently on some Windows setups: if names display incorrectly, use an INI saved in your system ANSI code page or report the encoding and Windows locale.

## Linux / Proton

GE-Proton (seen on 11-19) can run out of memory when Independence FM opens long MP3 files, because its media reader decodes the whole file ahead of playback. If the game crashes shortly after tuning in, move your `User Music` files elsewhere and use silent placeholders with large packets instead:

```sh
for i in 1 2 3 4 5; do
  ffmpeg -f lavfi -i anullsrc=r=48000:cl=stereo -af asetnsamples=n=48000 \
    -t 300 -c:a pcm_s16le -f asf "radio_$i.wma"
done
```

Then run a complete User Music scan in the game's audio settings. Each file is about 58 MB.

## Pause recovery and known limitations

- On resuming from the pause menu, RadioStream advances Independence FM toward the current stream position. Short gaps under 250 ms continue from the buffered position when possible. Larger jumps use a 120 ms transition.
- On the verified Steam 1.2.0.59 executable, the mod can also replace queued PCM with fresh audio at the software mixer's copy stage. It enables this path when it identifies a matching 48 kHz Independence FM voice. Other builds or mixer paths can still briefly play audio queued before the pause.
- Playback starts or resumes after a two-second PCM buffer is available. If the buffer runs out, the mod fades to silence while it refills.
- Some HLS sources may stall/reconnect; switch requests can be delayed while a blocking network read is in progress.
- This is not an official Rockstar Games product or affiliated with the game, station owners, or BASS developers.
