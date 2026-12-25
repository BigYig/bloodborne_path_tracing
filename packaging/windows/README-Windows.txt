Bloodborne Path Tracing for Windows v1.0.0
==========================================

This unofficial project builds on Supermedo's Windows 1.9.9 release.
Back up your saves before playing. See RELEASE_NOTES.md for known issues.
Extract the player ZIP into its own writable folder, separate from any other installation.

Graphics component terms
- Review COMPONENT_TERMS.md and the supplier documents in the license list on first start.
  Select the agreement checkbox and Continue to use the included graphics components.
  Cancel closes the packaged launcher. Nothing is sent online by this step.
- The launcher remembers the document fingerprint in
  %APPDATA%\bbport-pt-launcher\component-terms.sha256. Changed terms require a new review.
- See THIRD_PARTY.md for the free software licenses, corresponding source archives and
  a guide to licenses/runtime-sources.csv. Source downloads are available separately.

No game files are included. You need your own decrypted dump of Bloodborne, any retail edition
(US CUSA00900, EU CUSA00207, the Game of the Year editions such as CUSA03173, ...): the folder
with eboot.bin, sce_module, sce_sys, dvdroot_ps4, the 1.09 update copied over the base game.
Game version 1.09 is needed for the community patches (60/90/unlocked FPS, resolution,
effects); other versions run at 30 FPS.

Requirements
- Windows 10 (1903 or later) or Windows 11, 64-bit.
- An Intel Core of the 4th generation (Haswell, 2013) or newer, or an AMD Ryzen: the game uses
  instructions of the PS4's processor (AVX, BMI1, MOVBE, LZCNT). Intel 2nd and 3rd generation
  (Sandy and Ivy Bridge) run with translated instructions, best effort. On a processor without
  AVX (many Pentium and Celeron models) the game says what is missing.
- A Vulkan 1.3 graphics card with a current driver. Path tracing requires hardware ray tracing,
  ray queries, acceleration structures and ray tracing position fetch.
- About 6 GB of free memory commit (RAM + page file), 10 GB for 1440p/4K output.
- Python is included. AMD's DirectX 12 FSR 4 and frame generation features may require
  the Microsoft Visual C++ Redistributable for x64.

Starting
- Bloodborne.exe opens the launcher. The first time, a short guide picks your game folder and
  the settings for your PC; then press PLAY. The "Play" page checks the game version, saves,
  graphics card and FSR 4 assets. The pages marked EXPERT in the side bar (All graphics, Game
  files, Cheats, Your PC, Advanced) appear with the "Expert view" switch at its bottom; the game
  folder can be changed later on "Game files".
- Play Bloodborne.exe starts the game straight away with the settings saved in the launcher,
  without opening it. Set things up once in Bloodborne.exe, then use Play Bloodborne.exe (or a
  shortcut to it, or "Add to Steam" on "Launcher customization"). If no game folder is chosen
  yet it opens the launcher. Bloodborne.exe --play does the same. The log goes to
  user\last_run.log.
- Launcher customization -> "Desktop shortcut" puts Bloodborne on the desktop.
- The PT launcher has its own preferences and does not install stock bbport updates.
- For path tracing, use a GPU with hardware ray tracing. Choose PT Quality in
  Picture & performance or in the game with Insert or L3+R3. F10 switches path tracing on or
  off. Restart once when enabling it if the session started without an RT scene.
- Low disables volumetric fog. Med uses Fine fog. High and Ultra use Ultra fog. High adds
  reactive mist, fog physics and more indirect light samples. Ultra traces indirect light
  at full rate, checks every lamp in reach and adds reflection samples on rough surfaces.
- Choose Custom in the game to adjust individual settings. Extra indirect light samples
  require at least two light bounces. Extra rough reflection samples require at least two
  reflection rays. Custom remembers your choices when you switch presets. Choose upscaling
  separately.
- Under Custom, turn on Volumetric fog and choose Coarse, Normal, Fine, Very fine or Ultra
  from Fog quality. Finer sampling sharpens wisps and light shafts. At high render resolutions
  the two highest settings can look the same because they share a memory limit.
- PT Water controls reflections and refraction on water. It keeps your choice across presets
  and works independently of fog. Some water surfaces need a restart to take full effect.
- Custom lets you disable the player light and fill lights separately. Eye adaptation adjusts
  exposure automatically. You can turn it off and still use Glare.
- Keep game's own fog restores the original fog at full strength and turns off PT far haze.
  Local mist stays visible. Turn the option off to restore the area's fog and haze settings.
- Low disables RT foliage. Med blocks light through leaves and treats them as solid for
  bounced light. High and Ultra trace the gaps between leaves and let light shine through.
  In Custom you can adjust each foliage option separately.
- Keep the four rt_*.txt files next to Bloodborne.exe. They contain lighting and
  material settings for the game world.
- Launcher customization -> "Launcher language": English, Russian, Arabic, Spanish, Portuguese,
  French, German, Italian, Polish, Turkish, Chinese, Japanese, Korean (default: the Windows
  language).
- Gameplay -> "Text language" and "Voice language" are separate. Brazilian Portuguese
  text uses the game's porbr files; voice tracks can use a different language. "As in the game"
  keeps the original voice selection. A missing translated file falls back to the original.
- In the game, Insert (or L3+R3 on a gamepad) opens the port's menu (upscaler, resolution,
  effects). Keyboard: WASD move, arrows camera, Space Cross, Left Shift Circle, E Square,
  Q Triangle, 1/3 L1/R1, R/F L2/R2, Z/C L3/R3, I/K/J/L d-pad, Enter Options, Tab touchpad
  (left half), Backspace touchpad (right half). Xbox controllers: Back + d-pad left/right clicks
  the left/right touchpad half (gestures / key items), Back alone the left half.

Data
- Saves and shader caches default to user\ next to Bloodborne.exe. You can choose
  other folders in the launcher. Keep separate save folders for independent installations.
- The launcher stores preferences in %APPDATA%\bbport-pt-launcher\settings.json.
  Graphics settings are in bbport.ini next to Bloodborne.exe.
- Backups go in save_backups under the saves folder (user\save_backups by default).
  PT keeps a second copy in %APPDATA%\bbport-pt-launcher\save_backups.
  Existing archives in the original launcher's AppData folder stay in place.
  To import one, open Saves -> Backups -> "Add a backup file..." and choose the ZIP.
- Generated files (prepared game image, patches): out\.

Online play (beta)
- To play offline, uncheck "Play online" in step IV of setup.
- For online play, open "Online play" and tick "Play online". To use SuperMedo Server,
  sign in with Discord, or with your Online ID and password, or make a free account there.
  Press "Test connection", then PLAY and choose online at the title screen.
- Messages, bloodstains and ghosts come from SuperMedo Server's game server.
  Everyone in a session needs game version 1.09 and the same server.
- For issues specific to path tracing, contact the maintainers of this fork.

Cheats
- The "Cheats" page (expert view) has cheats (never die, enemies do not see or hear you,
  Rally never fades, control the targeted enemy) and gameplay tweaks (no Rally, camera further
  away, no camera auto-rotation, run with less stick tilt, ragdoll physics, the Japanese/Asian
  button layout: Circle confirms and interacts, Cross cancels and dodges, and the button icons
  follow). They are game patches for 1.09, applied when the game starts.

Problems
- For help with path tracing or to report a bug, join BigYig's Discord
  https://discord.gg/U3JJJhCj8
- Help checks the game folder and this PC and has the known problems with their fixes; after a
  game that ended with an error it names the cause its log shows.
- Black screen at start: Help -> "Only a black screen" -> "Clear the shader cache", then start
  again (the first minutes stutter while the cache is rebuilt).
- Click Report beside Play to save the latest session, or use Help ->
  "Report an earlier session" to choose either of the two previous runs.
  The launcher keeps up to 10 MiB per new log in the saves folder. Long logs
  keep the startup and most recent messages.
- The ZIP in reports contains pt-summary.txt, a log excerpt, current settings
  and PC information. Review it for personal details before sharing it with
  the path tracing maintainers. Include the scene and what you were doing.
- For more detail, use Expert view -> Advanced -> Diagnostics -> "Detailed
  PT diagnostics" before pressing Play. It adds frame statistics and GPU
  timings for one session, including in-game restarts. Profiling can affect
  performance. Developer builds always print detailed renderer messages.

Upscaling
- Choose "FSR 4.1 (experimental)" in Upscaler, then open "FSR 4.1 Settings" to
  select a supported method. Both 4.1.2 and 4.1.1 offer AMD DX12. Vulkan uses
  AMD's runtime for 4.1.2 and fsr4vk for 4.1.1. You can switch methods in game
  with Insert or L3+R3. "Download fsr4vk" repairs missing or changed files.
  See docs\FSR41_WINDOWS.md for method selection and docs\FSR411_WINDOWS.md
  for 4.1.1 requirements and measurements.
- AMD FSR SDK 2.4 upscaling includes the DX12 and Vulkan runtimes. See
  docs\FSR24_UPSCALING.md for the available methods and requirements.
- DLSS: NVIDIA GeForce RTX 20 series or newer with a current driver (All graphics ->
  Upscaler -> DLSS, or the in-game menu). On other GPUs the option is greyed out.
- All graphics -> "Motion-vector cache (experimental)" is off by default. With FSR and
  object motion vectors enabled, it can reuse render targets to reduce GPU waits,
  at the cost of additional VRAM. Applies at the next game start, including shortcuts.
  See docs\OBJECT_MOTION_CACHE.md for comparison steps.
- FSR 3.1 works on every GPU. FSR 4 needs its assets in fsr4_shaders\ (included in this
  package, or All graphics -> "Download FSR 4 assets"); GPUs without the required shader
  features fall back to FSR 3.1 by themselves.

Frame generation
- All graphics -> Frame generation offers AMD ML-FG 4.0.1 on a supported RX 9000,
  alongside the existing FSR 3.1 and DLSS methods. ML-FG generates one intermediate
  image per game frame (2x, SDR). The launcher checks the selected GPU, Windows 11,
  driver/runtime and GPU sharing; an unsupported saved selection falls back to FSR 3.1.
  With HDR output active, bbport displays rendered game frames and skips FG.
  Details and measurements: docs\ML_FRAME_GENERATION_WINDOWS.md.
- The AMD SDK 2.4 runtime also supplies ML-FG 4.0.2. See docs\SDK24_ML_FG.md.

Mods and patches
- Put each mod in its own folder under mods\ (dvdroot_ps4\..., or chr\, parts\, ... directly);
  enable and order them on "Mods & patches". The game files are never changed. Without Windows
  Developer Mode the port links folders with junctions and files with hard links; when the game
  is on another drive, the temporary mod view is made next to the game folder.
- Third-party patches: shadPS4/GoldHEN XML files for 1.09 in patches\.
- The launcher includes the offline Chalice glyph catalog.

Credits
- This independent build is based on Bloodborne for Windows 1.9.9 by Mohammed Albarghouthi
  (Supermedo) and contributors, https://github.com/Supermedo/bloodborne_pc/tree/windows-v1.9.9.
- Online play: shadPS4 0.20's network code and shadNet by the shadPS4 team, put together by
  Awaken (https://github.com/Awakenchan/BloodBorneButPc).
  The first online version was built on shadp2p by Wozzardman.
- bbport (the Linux port this is built on): https://github.com/deadinside28/bloodborne_pc
- The optional bbport_dlss.dll bridge uses the NVIDIA DLSS SDK and NGX for Super Resolution
  (nvngx_dlss.dll), Frame Generation (nvngx_dlssg.dll) and Ray Reconstruction (nvngx_dlssd.dll).
  Its MIT-licensed source is adapted from IFreemz's shadPS4 Bloodborne DLSS/FSR bridge.
  See licenses/bbport_dlss-LICENSE.txt and NVIDIA's separate licenses/NVIDIA-DLSS-LICENSE.txt
  in packages with DLSS support. NVIDIA, GeForce RTX and DLSS are trademarks of NVIDIA Corporation.
- See README.md for the full credits and licenses, including projects and patch authors.
- The port's own code uses GPL-2.0-or-later. The FSR 4.1 launcher files use GPL-3.0-or-later.
  The combined program uses GPL-3.0-or-later (licenses\GPL-3.0.txt).
