# Menu bar appearance

The built-in shell owns these preferences. Settings sends the methods below
to `org.cutefish.MenuBar` at `/MenuBar` (same interface name, session bus).
The shell updates its view immediately and serializes changes to `shell.conf`.

| Key (under MenuBar) | D-Bus method | Default |
| --- | --- | --- |
| ShowBackground | setBackgroundShown(b) | false |
| BackgroundGradient | setBackgroundGradient(b) | false |
| BackgroundTone | setBackgroundTone(s) | system |
| BackgroundOpacity | setBackgroundOpacity(i) | 60 |
| ShowClockDate | setClockDateShown(b) | true |
| ShowClockSeconds | setClockSecondsShown(b) | false |

Tone accepts `system`, `light` or `dark`. System follows the desktop's current
light/dark appearance, including changes while the bar is visible. A manual
tone is fixed. Wallpaper is sampled for foreground contrast, not for the tint.
Legacy `wallpaper` and `auto` values are migrated to `system`; those D-Bus
aliases are still accepted from older clients. Unknown persisted values fall
back to the system theme; unknown D-Bus values are ignored. Opacity is
clamped to 20–100%. The optional vertical fade keeps the chosen tint and opacity at
the top and fades its alpha linearly to zero at the bottom, without tinting
or blurring the wallpaper at the lower edge. All three choices are
retained while the background is switched off.
Icons and text adapt to the tint blended over the wallpaper; forced opaque
rendering takes precedence.

A visible maximized application on the bar’s own monitor temporarily makes
the bar solid dark with light text, no gradient and no blur, including hover
plates. Leaving that state restores the current preferences without changing
them. Fullscreen keeps its existing auto-hide behavior.

The clock respects the session locale and hour
cycle, and only schedules per-second updates when seconds are visible.
