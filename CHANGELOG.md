# Megler for Windows Phone 8.1

## Unreleased

### Test build 0.2.0.26

- Draw more OpenGL games straight to the phone display, including games below the status bar. Reuse scaled rows and cache readback capabilities per context.
- Save one full-screen buffer when the CPU compositor starts without an Android overlay. Release the scaling buffer after 60 consecutive native-size uploads.
- Grow Java class tables in pages, keep class listings temporary and speed up common array operations and text searches.
- Handle the ARM multiply, stack alignment and branch instructions found in Opera Mini 99.9.2254.3456. The offline ARM test reached the first-run screen.
- Send plain text to the system clipboard where available. On Phone 8.1, use the Copy command on a text range in the active window.

### Test build 0.2.0.25

- Show Copy, Cut, Paste and Select All in white on a dark background, with a highlight when pressed.
- Restore the storage permission check that Facebook Lite uses before loading its gallery on Android 7.1.
- Reuse temporary theme values and share large-object scans across garbage collector threads to reduce work during screen changes in large apps.

### Test build 0.2.0.24

- Show Camera Roll under `DCIM/Camera` in Android galleries. Keep existing local camera folders intact and reuse the phone listing when scanning both paths.
- Long-press and drag to select text. Android keeps formatted clips within the session and sends plain text to the Windows Phone copy command.
- Try the Facebook Lite startup workaround for Instagram Lite versions that support Android 7.1.
- Skip unnecessary video redraws, return GPU staging bitmaps to the pool sooner and tolerate frame allocation failures. Ignore touches before the first app frame.

### Test build 0.2.0.23

- Let Messenger finish a tap when its gesture listener fails to load `X/XcF`. The pressed view receives the release and Android cancels the pending long press. The missing feature itself remains unavailable.

### Test build 0.2.0.22

- Support ARM floating-point loads from earlier addresses, including WebP constants on the preceding page. Recheck the value before reusing translated code.

### Test build 0.2.0.21

- Use the Windows Phone keyboard for Android text fields and reserve space for the keyboard and system status bar.
- Ask before recording audio. An Allow decision lasts for the current app session.
- Make the phone’s entire Pictures library readable on every launch. Remove the sharing switch and separate microphone launch button.
- Handle a missing feature class during a long press and recognize a registered ARM system call when the phone reports its second halfword.

### Test build 0.2.0.20

- Give one launch read access to the whole Windows Phone Pictures library from the app’s **…** menu. Load albums and thumbnails on demand.
- Choose **open with microphone** for apps that request recording. Capture stops when Megler leaves the foreground.
- Draw eligible fullscreen OpenGL frames straight into the display buffer. Use the measured refresh rate for pacing and log GPU handoff delays.
- Reduce garbage collector scratch space and spread large heap scans and JIT cache writes across smaller batches.
- Keep Messenger running when a tap requests its missing `X/XcF` class. That action still cannot complete.

### Test build 0.2.0.19

- Present Android frames on a dedicated thread. Keep the XAML launcher, keyboard and prompts on the UI thread.
- Wait for swap chain capacity before taking the newest frame on supported drivers. Reduce repeated GPU flushes during texture handoff.
- Log frame production, successful submissions, replacements and long gaps separately.

### Test build 0.2.0.18

- Use native Windows Phone XAML for the app list, demos, settings, app options and installer.
- Scan APKs in the background and load icons when their rows appear. Skip unchanged package lists and cached icon copies at launch.
- Stop polling an idle library. Create the Direct3D display only when an app opens, then release the launcher views. Android frames use a SwapChainPanel.

### Test build 0.2.0.17

- Keep OpenGL games on shared GPU textures after a late frame query when the device is healthy.
- Retain a small bitmap cache under memory pressure to reduce repeated uploads in Discord Phoenix. Allocation failures still trigger emergency eviction.
- Bring over upstream Megler’s file-backed DEX and JIT mappings, memory accounting and Swappy display timing for games.

### Test build 0.2.0.16

- Refresh Discord Phoenix messages when the app updates a container without redoing text layout.
- Add the Android 13 `BoringLayout` constructor used by RedReader’s gallery.
- Reduce default Java worker stack reservations, return unused heap blocks sooner and evict GPU caches before the phone runs out of memory. Pause GPU recovery during critical memory pressure.
- Signal completion of shared texture reads before presentation. Retry busy flips with the latest complete game frame and limit catch-up after a slow frame.
- Remove adaptive OpenGL resolution. Keep the fixed OpenGL limit, native resolution and adaptive composition.

### Test build 0.2.0.15

- Compare recorded window content before repainting. Repeated layout requests can leave unchanged pixels alone while rebound chat rows still refresh.
- Skip unnecessary text measurements and reduce temporary allocations during layout and drawing.
- Reuse small SQLite write statements and cut file-position calls on the phone. Journal and sync settings stay unchanged.
- Post Android `HardwareRenderer` frames to surfaces and RGBA image readers. Shadow lighting is still unavailable.

### Test build 0.2.0.14

- Refresh cached rows when layout changes their content without resizing them. This targets blank messages and stale channel names in Discord.
- Return the visible line range for clipped Android text layouts.
- Expose the queue head, idle state and message flags that Facebook Lite checks. Recycling a message clears its payload and callback.

### Test build 0.2.0.13

- Correct touch positions in GLSurfaceView games with native Android resolution and fixed or adaptive OpenGL scaling. Pause adaptive changes during gestures.
- Reduce touch-event copies when scrolling through nested views. Notify parent layers when cached children change.
- Remove forced measurement reuse, redraw suppression during layout, the rectangle pool and temporary Discord callback logging.

### Test build 0.2.0.12

- Use Windows Phone system fonts for Android families. Removed the font picker and kept app-supplied icon fonts.
- Fix text shifting after a styled inline image and draw rounded borders with per-corner radii.
- Reduce temporary objects during styled text and theme lookups. Allow more space between collections when the phone has ample memory.

### Test build 0.2.0.11

- Prefer native D3D11 event queries for shared OpenGL frames when ANGLE exposes its device.
- Compensate for timer oversleep and log GPU synchronization, compositor handoff and UI presentation separately.
- Add optional [adaptive OpenGL resolution](docs/WP81.md#graphics) for supported games. Existing graphics preferences are preserved.

### Test build 0.2.0.10

- Implemented character bounds and single-line text drawing paths used by chat views. Rebinding a row now invalidates its recorded content even when the size stays the same.
- Reuse repeated leaf measurements and damage rectangles, combine duplicate redraw requests during layout, and finish keyboard inset callbacks in one frame.
- Reduce Java worker startup overhead and return empty heap arenas sooner on memory-constrained phones.
- Scan ARM libraries in blocks during island sizing. The loader reports sizing and address reservation separately.
- Encrypted DNS accepts whichever address family finishes first, with a short wait for the other and one retry on timeout.

### Test build 0.2.0.9

- Discord’s WebAssembly worker gets at least 1 MiB of native stack. A bounded trace follows its first bridge callbacks after drawing.
- After one failed cold retry, Megler can reuse the framework JIT cache while rebuilding the app cache.
- The ARM loader skips unnecessary relocation passes and scans code in blocks.
- Hardware with Direct3D feature level 9_3 can share BGRA textures through the rebuilt ANGLE driver. Readback stays available when sharing fails.
- [Limit OpenGL resolution](docs/WP81.md#graphics) lets supported games draw fewer pixels while Android keeps its native UI resolution.

### Test build 0.2.0.8

- The launcher now streams APKs, splits and bundles in 512 KiB blocks and shows progress in MiB. A failed import reports the file number, step and Windows error code.
- A standalone APK only appears in the library after the full copy succeeds.

### Test build 0.2.0.7

- [Graphics settings](docs/WP81.md#graphics) let you toggle adaptive composition and render Android at native resolution.
- OpenGL ES 2 games can use three readback buffers. Compatible drivers can share fenced textures directly with Direct2D.
- Frame pacing accounts for Windows timer rounding. The log reports long gaps and readback costs. Periodic JIT cache saves run at lower priority.

### Test build 0.2.0.6

- Facebook Lite and other Fresco apps can reserve large bitmap placeholders without allocating pixels. Near the phone’s memory limit, Megler starts GC sooner and releases more cached images.
- H.264 playback can reuse the last output texture during a burst and keep hardware decoding active.
- OpenGL games can switch from slow texture uploads to CPU blending while preserving Android overlays. [Compare rendering modes](docs/WP81.md#compare-rendering-modes).
- [Upstream fixes](docs/STRUCTURE.md#upstream-changes) cover long vector paths, fullscreen WebView redraws, zero-size text, startup and file I/O.

### Test build 0.2.0.5

- Deploy one APPX. Opening a different Start tile gives [manual switching instructions](docs/WP81.md#switch-or-close) and keeps the current session open.
- Select [Segoe WP](docs/WP81.md#app-font) for Android sans-serif text, or keep the Android default.
- Preserve small glyphs during delayed drawing and limit queued swipe positions in Facebook Lite.
- Rebuild the display after GPU loss. Reuse small textures and compose OpenGL layers on the GPU even on supported phones without texture sharing.
- Let the collector handle low-memory notifications in the background and return empty heap arenas sooner near the phone’s memory cap.

### Earlier test builds

- Choose [DNS over HTTPS and log detail](docs/WP81.md#dns-and-logs) in the launcher. Settings also apply to Start tiles.
- Overlap ES2 frame readback with rendering on supported GPUs, smooth late frames and support GPU conversion of H.264 420O video.
- Clean up runtime state when threads exit and cache the phone’s DNS server list for one second.

- Compose supported OpenGL SurfaceViews on the GPU. Resume normal frame spacing after a stall and report the slowest swap in each five-second interval.
- Skip non-heap addresses during Java stack scans. Return unused heap pages and reduce graphics caches as the phone approaches its memory limit.
- Give apps the [phone’s time zone and battery level](docs/WP81.md#clock-and-battery).

- Keep supported Java TextureView frames on the GPU. Speed up scaling and opaque rows when OpenGL needs CPU composition.
- Avoid a full-frame copy during software H.264 playback. Reuse GPU slots after failed video conversions and check for a working HEVC decoder.
- Fix missing textures on some Lumia GPUs and let WebRTC select a recordable EGL configuration.
- [Install multiple apps](docs/WP81.md#import-from-your-phone) from **+ add app**. Mix standalone APKs, split sets and Android bundles. Review all apps before installing and check each result.
- Restore disabled Android framework animations for all apps, including store installs and safe start.
- Detect bundles sent as APKs by stores. Show the reason for failed installs, including missing splits and unsupported processors.
- Reduce screen copying, reuse text layouts and skip unnecessary APK scans. Speed up common Java string operations and socket polling.

## 0.2.0.0

- **Store installs** — Approve APK or split APK requests inside Megler. Check the package ID before updating.
- **Unresponsive apps** — Choose **wait** or **close** if startup stalls or an app stops responding to touch.
- **Start tiles** — Added an optional companion for switching apps. Removed in test build 0.2.0.5.
- **Delete app** — Removing the last copy now clears private data and caches. The original APK and shared downloads stay.
- **Packaging** — ARM builds ship unsigned. See [signing instructions](docs/BUILD.md#signing).

## 0.1.957.30

- Released launcher icons and unused graphics buffers sooner.
- Cleaned up timers, event loops and incomplete DEX cache writes.

[Earlier changes and tests](https://github.com/NLogDEV/megler-wp81/blob/v0.1.957.30/docs/WP81.md) · [Releases](https://github.com/NLogDEV/megler-wp81/releases)
