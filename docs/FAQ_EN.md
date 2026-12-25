# FAQ & Self-Check Guide

[简体中文](FAQ.md)

Please review this page before opening an issue. Most questions about auto-hide modes, system tray behavior, adaptive ink colors, remote access, and third-party shell tools are answered here.

## Contents

- [1. Why does the taskbar or menu bar auto-hide? (Visibility modes)](#1-why-does-the-taskbar-or-menu-bar-auto-hide-visibility-modes)
  - [Did Atrium quit when I launched a game? Why does the Win key open Windows Start?](#did-atrium-quit-when-i-launched-a-game-why-does-the-win-key-open-windows-start)
  - [Why does the taskbar stay behind when I move the pointer to another display?](#why-does-the-taskbar-stay-behind-when-i-move-the-pointer-to-another-display)
  - [How do I pin a portable app missing from the taskbar picker?](#how-do-i-pin-a-portable-app-missing-from-the-taskbar-picker)
- [2. Tray shows "Windows notification area is unavailable" or clicks do not respond](#2-tray-shows-windows-notification-area-is-unavailable-or-clicks-do-not-respond)
  - [Can TranslucentTB or other taskbar customization tools conflict with Atrium?](#can-translucenttb-or-other-taskbar-customization-tools-conflict-with-atrium)
  - [How do I keep a tray icon visible?](#how-do-i-keep-a-tray-icon-visible)
- [3. Why do icon and text colors keep switching between dark and light?](#3-why-do-icon-and-text-colors-keep-switching-between-dark-and-light)
- [4. Why are global window open/close animations not supported? (Architecture)](#4-why-are-global-window-openclose-animations-not-supported-architecture)
  - [Will Atrium include cursor themes or wallpaper management?](#will-atrium-include-cursor-themes-or-wallpaper-management)
- [5. Atrium is invisible in remote desktop/recording, or glass only shows static wallpaper](#5-atrium-is-invisible-in-remote-desktoprecording-or-glass-only-shows-static-wallpaper)
  - [Why do I see a ghost cursor in the glass when I move the mouse over the taskbar?](#why-do-i-see-a-ghost-cursor-in-the-glass-when-i-move-the-mouse-over-the-taskbar)
  - [Why does WeChat lack the Genie effect or disappear behind the glass?](#why-does-wechat-lack-the-genie-effect-or-disappear-behind-the-glass)
- [6. Privileges, optional services, and clean uninstall](#6-privileges-optional-services-and-clean-uninstall)
  - [Why does the Win key open Windows Start only when certain apps have focus?](#why-does-the-win-key-open-windows-start-only-when-certain-apps-have-focus)
- [7. Still need to report a bug? What to include](#7-still-need-to-report-a-bug-what-to-include)

---

## 1. Why does the taskbar or menu bar auto-hide? (Visibility modes)

In **Settings › Taskbar › Visibility** and **Settings › Menu bar › Visibility**, the three modes work as follows:

| Visibility mode | Actual behavior | Available sub-options |
| :--- | :--- | :--- |
| **Visible** | Stays visible; **normal maximized windows do not hide it** | **Dodge windows**, **Keep room for windows**, **Hide for full-screen apps** |
| **Full screen** | Hides for **maximized, tiled/snapped full-screen, and true full-screen** windows | **Dodge windows** |
| **Always hidden** | Stays tucked away; moves into view when the pointer hits the screen edge | None |

### Common setups

- **Keep visible for maximized windows, hide only for games / full-screen videos / F11**:
  1. Set Visibility to **Visible** (sub-options only expand under **Visible**);
  2. Keep **Hide for full-screen apps** enabled (on by default);
  3. Turn **Dodge windows** off (whenever **Dodge windows** is enabled, any window touching the bar area triggers auto-hide);
  4. Enable **Keep room for windows** if you want maximized windows to stop above the taskbar instead of sitting behind it.
- **Why do a few custom-chrome apps (such as Adobe Photoshop) still cover the taskbar when maximized?**
  - Some apps using custom `WS_POPUP` frames ignore the system work area when maximized (especially on Windows 10) and cover the full screen. If **Dodge windows** is on, the taskbar steps aside as designed; turn **Dodge windows** off if you want Atrium to stay on top.

### Did Atrium quit when I launched a game? Why does the Win key open Windows Start?

If the Windows taskbar also reappears, check **Settings › System › Pause Atrium during games**. This option is off by default. When enabled, Atrium pauses rendering, background capture, and Win-key handling when it detects a running game to reduce the impact on frame rates. **Atrium stays running and resumes automatically when the game exits.** Switching back to the desktop can leave the game running.

- **To resume for this session**, right-click the Atrium icon in the Windows notification area and choose **Resume Atrium (paused for game)**.
- **To keep using Atrium during games**, turn off the setting. The taskbar still stays out of the way in full-screen games to prevent accidental clicks at the screen edge.

If the Atrium taskbar stays visible and the Win key works again as soon as you switch to the desktop, [check whether the foreground app is running as administrator](#why-does-the-win-key-open-windows-start-only-when-certain-apps-have-focus).

Related reports include [frame drops in games #318](https://github.com/wynter-yaxley/atrium-desktop/issues/318) and [the pointer disappearing in a game #337](https://github.com/wynter-yaxley/atrium-desktop/issues/337).

### Why does the taskbar stay behind when I move the pointer to another display?

Turn on **Settings › Displays › Taskbar follows the pointer**. Rest the pointer at the edge assigned to the taskbar on the target display, such as the bottom edge, for the **Cross-display dwell time** (450 ms by default). Crossing between displays alone does not move the taskbar. Finish dragging any files or icons and close any open Atrium panels before trying again.

### How do I pin a portable app missing from the taskbar picker?

Open Launchpad, right-click an empty area, choose **Add app…**, and select the program’s `.exe` file. Then go to **Settings › Taskbar › Pinned apps**, click **Add app…**, and select the newly added app.

---

## 2. Tray shows "Windows notification area is unavailable" or clicks do not respond

### Can TranslucentTB or other taskbar customization tools conflict with Atrium?

**When using Atrium, we recommend disabling all third-party customization tools that inject DLLs into Windows system processes.** Even tools that don’t inject DLLs can conflict with Atrium if they also control the taskbar, notification area, or desktop work area.

If the Windows taskbar keeps reappearing, tray icons disappear, clicks stop working, or maximized windows leave a gap, check the tools below. **This list groups tools by overlapping features.** They use different techniques, and conflicts depend on the version and enabled features.

| Feature | Common tools | What to disable or check first |
| :--- | :--- | :--- |
| Taskbar and tray replacements | **StartAllBack / StartIsBack / StartIsBack++ / ExplorerPatcher** | Classic taskbar and tray replacements. StartAllBack can be disabled for the current user |
| Taskbar appearance and behavior | TranslucentTB, RoundedTB, TaskbarX, TaskbarXI, 7+ Taskbar Tweaker | Transparency, rounded corners, icon centering, auto-hide, and mouse actions |
| Windows customization modules | Windhawk | Taskbar, tray, and Start menu mods such as Windows 11 Taskbar Styler and Taskbar height and icon size |
| Start menu and shortcuts | Start11, Start10, Open-Shell, Classic Shell | Start button replacement, Windows key handling, and taskbar enhancements |
| Desktop shells and docks | Seelen UI, WacOS, MyDockFinder, BitDock, Winstep Nexus, ObjectDock | Hiding the Windows taskbar, edge activation, and space reserved for a dock |
| Status bars and multi-monitor taskbars | YASB, DisplayFusion, Actual Multiple Monitors | Bars sharing the same edge, reserved work areas, and secondary taskbars |

- **TranslucentTB** adjusts the transparency of the Windows taskbar. It uses DLL injection to run code inside Windows Explorer (`explorer.exe`). Include it in your checks even if Atrium hides the Windows taskbar.
- **StartAllBack** and **ExplorerPatcher** can change the structure of the taskbar or notification area. When Atrium detects an active StartAllBack taskbar, it yields tray hosting and relies on Explorer to forward clicks. If the Windows taskbar is hidden, you may see “Windows notification area is unavailable.” See [#139](https://github.com/wynter-yaxley/atrium-desktop/issues/139) and [#172](https://github.com/wynter-yaxley/atrium-desktop/issues/172).

**How can I check for a conflict?** Quit the relevant tools or disable the features listed above. Restart Explorer or sign back in if prompted, then repeat the same steps with only Atrium running. If the problem goes away, re-enable the other tools one at a time and test after each change. If you confirm a conflict, let just one tool control the affected feature.

If the problem persists with Atrium alone, include the tool names and versions, the results before and after disabling them, and `core.log` in your report.

### Other tray checks

- **Full native tray interaction is supported**: Atrium supports **left-click, double-click, middle-click, and right-click context menus**, matching Windows' native tray behavior. The tray panel width also adapts automatically between **4 and 6 columns** based on icon count (for example, 5–6 icons form a single 5–6 column row, 7–8 icons split evenly into 2×4).
- **Check "Host tray icons"**: Ensure **Host tray icons** is enabled in Settings. If an app was launched before Atrium started, restart Atrium or reopen that app so it registers with Atrium's tray host.
- **Elevated apps (UIPI)**: If a tray app runs as Administrator while Atrium runs unelevated, Windows UIPI blocks standard-privilege messages to it. Run both at the same privilege level (or enable Atrium's administrator mode).

### How do I keep a tray icon visible?

Open the taskbar’s tray panel and drag the running app’s icon to the **top menu bar**. To keep a shortcut after the app exits, turn off **Settings › Menu bar › Only show running apps**. Turn it on to show the icon only while the app has a live tray icon.

---

## 3. Why do icon and text colors keep switching between dark and light?

This is Atrium's **automatic adaptive ink (contrast protection)**, not a rendering bug:

- Liquid/frosted glass surfaces (taskbar, popups, widgets) and the **Transparent** menu bar continuously sample the luminance of the wallpaper or windows behind them, smoothly switching between **dark ink** (over light backdrops) and **light ink** (over dark backdrops) so text, status glyphs, and monochrome icons remain legible.
- **To lock colors or keep colorful icons**:
  - **Taskbar**: Under **Settings › Taskbar › Text color**, switch from **Auto** to fixed **Light** or **Dark**.
  - **Menu bar**: Under **Settings › Menu bar › Menu bar style**, choose **Light**, **Dark**, **System** (fixed acrylic tint), or **Transparent** (adaptive ink per region); turn off **Monochrome icons** to keep original app and tray icon colors.

---

## 4. Why are global window open/close animations not supported? (Architecture)

Atrium runs in its own processes to prioritize system stability and compatibility.

- **Atrium never injects DLLs into Windows (`explorer.exe`, DWM, or any third-party process)** and never patches system files.
- This prioritizes **system stability, Windows update resilience, and safety** (avoiding third-party crashes and false positives from antivirus or game anti-cheat software).
- Because of this non-invasive design, global open/close animations for arbitrary Windows applications are **out of scope**: without process/DWM injection, intercepting window creation and destruction out-of-process requires constant full-window background snapshotting and races against unrendered first frames or already-destroyed windows, causing white/stale flashes, double animations, and high memory/CPU usage.

### Will Atrium include cursor themes or wallpaper management?

**No.** Mature tools already cover both needs. You can apply a complete pointer scheme through Windows or a dedicated cursor utility, rotate images with the Windows wallpaper slideshow, or manage live wallpapers with Wallpaper Engine.

To keep Atrium lightweight and avoid conflicts with other customization tools, Atrium leaves your system pointer and wallpaper settings in place. It won't replace your cursors, include a wallpaper library or slideshow, or switch glass presets with each wallpaper. We’ll focus on compatibility with existing tools and on keeping glass effects consistent and text readable across different backgrounds.

---

## 5. Atrium is invisible in remote desktop/recording, or glass only shows static wallpaper

These two frequently reported behaviors are **two sides of the same mechanism** under **Settings › System › Remote control compatibility** (**Disabled / Auto / Always enabled**):

### Case A: Atrium does not appear in remote desktop, screen sharing, or recordings

- To keep the glass from capturing itself, Atrium normally excludes its windows only from DXGI Desktop Duplication. Remote desktop and recording tools that use the same method also miss those windows. If Atrium falls back to Windows Graphics Capture (WGC), it must exclude those windows from capture system-wide, which can affect other screenshot and recording tools too.
- **Fix**:
  - For **RustDesk** or **UU Remote**: keep **Remote control compatibility** on **Auto** (detecting RustDesk also requires **Host tray icons** enabled and the RustDesk tray icon visible).
  - For **ToDesk, Parsec, OBS, screen sharing**, or other remote tools: set **Remote control compatibility** to **Always enabled**.

### Case B: Taskbar/panel glass shows only static wallpaper instead of live windows behind it

- **Most common cause (Remote control compatibility is active)**: Whenever remote control compatibility is active, Atrium stops live desktop capture so remote tools can see Atrium without recursive glass artifacts, and **switches the glass backdrop to static wallpaper**.
  - Even if you did not select **Always enabled**, keeping the default **Auto** mode while **RustDesk** or **UU Remote** is running in the background automatically triggers this mode.
  - **To restore live refraction**: exit RustDesk / UU Remote when not in use, or set **Settings › System › Remote control compatibility** to **Disabled**.
- **Hybrid GPU laptop / capture fallback**: On some iGPU + dGPU laptops, if desktop capture fails or returns black frames due to GPU adapter mismatch, Atrium falls back to wallpaper so the glass does not turn black. In Windows **Settings › System › Display › Graphics**, set `Atrium.exe` to **Power saving** (matching the display-driving GPU) and restart Atrium; if it persists, attach `core.log`.

### Why do I see a ghost cursor in the glass when I move the mouse over the taskbar?

On some devices, the desktop image captured by DXGI already includes the pointer. The glass blurs and refracts that copy along with the background, so you may see a faint second pointer next to the real one as you move the mouse.

**To avoid the ghost cursor, try setting Settings › System › Remote control compatibility to Always enabled.** The glass will show static wallpaper and lose live refraction. You can restore your previous setting after testing.

Atrium originally used WGC, which can omit the pointer but can also hide Atrium windows from screenshots, recordings, and remote sessions. To keep those windows visible in more tools, Atrium [switched to DXGI by default](https://github.com/wynter-yaxley/atrium-desktop/commit/2d937953a8611b5cdd714251bb694c87b51731b0). See [#254](https://github.com/wynter-yaxley/atrium-desktop/issues/254#issuecomment-7270845636) and [#575](https://github.com/wynter-yaxley/atrium-desktop/issues/575).

### Why does WeChat lack the Genie effect or disappear behind the glass?

Move Notepad behind the taskbar. If the glass shows Notepad but only shows the wallpaper behind WeChat, check **WeChat › Settings › General › Hide Weixin main window during demonstration**. When enabled, Windows may exclude the WeChat window from capture. The glass then shows whatever is behind WeChat, and the minimize animation may have no window snapshot to use.

If you do not need to hide your chats, turn off the option, quit WeChat completely, reopen it, and test both the glass and the minimize animation. **Your chats may then appear in recordings and screen shares.** Leave the option enabled if you need that protection.

[A WeChat user confirmed this restored live glass in #302](https://github.com/wynter-yaxley/atrium-desktop/issues/302#issuecomment-7474547378). If the glass shows only wallpaper for every app, see Case B above.

---

## 6. Privileges, optional services, and clean uninstall

- **No administrator rights or background services by default**: Atrium runs normally as a standard user with no background Windows services.
- **Optional Enhanced Search service**: Only when you explicitly enable **Enhanced search** (NTFS index) in Spotlight does Atrium request a one-time UAC prompt to install the optional `AtriumIndexer` service. It can be removed anytime from Settings or the uninstall script.
- **Clean restoration**: Exiting or uninstalling Atrium restores the native Windows taskbar automatically.

### Why does the Win key open Windows Start only when certain apps have focus?

When Atrium runs with standard privileges and the foreground app runs as administrator, Atrium lets Windows handle **Win** and **Win + number**. Pressing Win may open Windows Start, and Win + number no longer follows the order of apps on the Atrium taskbar. This can happen even with **Pause Atrium during games** turned off.

The difference in privileges also affects window management. **Stage Manager** skips windows running with higher privileges than Atrium, and those windows minimize without Atrium’s **Genie effect**.

**How can I check?** Press Win on the desktop or in File Explorer, then try again with the affected app (such as OBS) in focus. If the problem occurs only in that app, open **Task Manager › Details**, right-click a column heading, choose **Select columns**, and enable **Elevated**. Compare the entries for the app and Atrium.

If the app does not need administrator rights, quit it completely and reopen it with standard privileges, then try again. If it needs administrator rights, switch to the desktop before pressing Win. You can leave Atrium running with standard privileges.

---

## 7. Still need to report a bug? What to include

If your issue is not covered above, please use the Bug Report template and include:

1. **`core.log` (required)**: Press `Win + R`, enter `%LOCALAPPDATA%\Atrium\logs`, reproduce the issue, attach `core.log` (rename to `.txt` if upload is rejected), and note roughly when it happened. Add `settings.log` for Settings UI issues.
2. **Crash dump (only on crash)**: Zip the matching `crash-*.dmp` from the same folder and attach it (review for sensitive memory content before posting publicly).
3. **Screenshot or short video**: Essential for layout, color, glass, flicker, or animation issues.
4. **System details**: Atrium version (Settings › About), Windows version (`Win + R` › `winver` second line), plus monitor resolution, scale, HDR state, and GPU model.
