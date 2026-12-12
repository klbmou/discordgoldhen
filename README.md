# discord_lite

PS4 13.52 GoldHEN background plugin for Discord Rich Presence + Voice.

## Install

1. Build `build\discord_lite.prx` with `build.bat`.
2. Copy it to `/data/GoldHEN/plugins/discord_lite.prx` on the PS4.
3. Create `/data/GoldHEN/plugins/discord_lite.ini`.
4. Reboot or reload the GoldHEN plugin.

## Config

```ini
token=YOUR_DISCORD_USER_TOKEN
guild_id=
channel_id=
application_id=
details=Playing on PlayStation 4
state=PS4 13.52
large_image=
small_image=
name_override=
enabled=1
show_idle=0
poll_interval=3
debug=0
```

`token` is required. `application_id` enables Discord artwork; leave
`large_image` empty to use the lower-case title ID as the asset key.
Presence is updated when the foreground game changes.
