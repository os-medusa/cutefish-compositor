# Menu bar appearance

The built-in shell owns these preferences. Settings sends the methods below
to `org.cutefish.MenuBar` at `/MenuBar` (same interface name, session bus).
The shell updates its view immediately and serializes changes to `shell.conf`.

| Key (under MenuBar) | D-Bus method | Default |
| --- | --- | --- |
| ShowBackground | setBackgroundShown(b) | false |
| BackgroundGradient | setBackgroundGradient(b) | false |
| BackgroundTone | setBackgroundTone(s) | wallpaper |
| BackgroundOpacity | setBackgroundOpacity(i) | 60 |
| ShowClockDate | setClockDateShown(b) | true |
| ShowClockSeconds | setClockSecondsShown(b) | false |

Tone accepts `wallpaper`, `light` or `dark`. Unknown persisted tones fall back
to wallpaper; unknown D-Bus values are ignored. Opacity is a percentage clamped
to 20–100. The optional vertical fade keeps the chosen tint and opacity at
the top and fades its alpha linearly to zero at the bottom, without tinting
or blurring the wallpaper at the lower edge. All three choices are
retained while the background is switched off.
Icons and text adapt to the tint blended over the wallpaper; forced opaque
rendering takes precedence. The clock respects the session locale and hour
cycle, and only schedules per-second updates when seconds are visible.
