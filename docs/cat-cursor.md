# Cat Cursor companion

An optional native visual effect inspired by interactive cursor playgrounds. All
artwork and pose logic are original C++ vector drawing; there are no downloaded
sprites, web runtime, audio, global event hooks, or additional dependencies.
The real XCursor or Wayland cursor and its exact hotspot remain authoritative.

Enable **Settings → Personalization → Cursor Style → Cursor effects →
Cat companion**. The optional effect is disabled by default. It can also be
configured in `$XDG_CONFIG_HOME/cutefish/cursor.conf` (normally
`~/.config/cutefish/cursor.conf`):

```ini
[Appearance]
CatCursor=true
```

The compositor reloads this preference while the session runs. Set it to
`false` to disable it. The companion is drawn only when the pointer is visible,
outside restricted sessions and pointer locks. On touch input, explicit cursor
hide or a null-buffer client cursor, it disappears. It follows logical
coordinates, flips before output edges and rasterizes original vector art at
cursor density. A cursor-inclusive capture includes the companion; ordinary
window and cursor-free output capture do not.

Controls:
- Motion alternates two walking poses; very rapid local motion briefly produces
  a dizzy expression.
- Primary, secondary and middle press raise the left, right and both paws.
- Scrolling rotates through six poses.
- Three seconds without movement/interaction puts the cat to sleep. Sleep is
  a static pose with no recurring animation timer.

The regular hardware cursor remains eligible for the KMS cursor plane. The
companion is a small, input-transparent scene node, so an enabled moving or
reacting cat can add a damaged region and require composition. It does not
promise hardware-only updates. Disabling the feature restores normal cursor
behavior; the companion does not replace application-specific cursor shapes.
