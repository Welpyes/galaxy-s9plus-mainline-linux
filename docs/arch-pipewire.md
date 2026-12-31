# Galaxy S9+ PipeWire playback

The PipeWire + microSD USERDATA image includes the S9+ playback rule in
`/etc/wireplumber/wireplumber.conf.d/51-star2lte-pipewire.conf`.
It needs no local driver packages. Leave the stock VENDOR partition intact
for ABOX firmware extraction on first boot.

## First login

Arch's PipeWire sockets exclude root. Change the root password first, then
set a private password for the locked `alarm` account with `passwd alarm`.
Log out and log back in as `alarm` on the phone or USB serial console.
This account has audio device access even without a local graphical seat.
Use `wpctl status` to check the selected output before playing sound. Keep
the volume low and start with headphones off your ears.

```bash
wpctl status
wpctl inspect @DEFAULT_AUDIO_SINK@ | grep -E 'node.name|api.alsa.(disable-tsched|period-size|period-num|headroom)'
pw-play /usr/share/sounds/alsa/Front_Left.wav
speaker-test -c 2 -r 48000 -t wav -l 1
```

To change the output, use `wpctl set-default ID` with a sink ID from
`wpctl status`, then start a new playback stream. Expect
`disable-tsched` to be `true`, `period-size` and `headroom` to be `2048`,
and `period-num` to be `8`. Check `pw-top` during playback: the output's
`ERR` count should stay steady. Samsung's speaker protection is unavailable.

## Timing and scope

ABOX polls for audio events every 20 ms. The rule uses ALSA period events
instead of PipeWire's timer and adds one period of headroom. This trades
some latency for steadier playback. In a silent test on kernel `#19`,
each output accumulated 21 errors with the defaults and zero with the rule.
The owner also confirmed smooth playback with the rule installed manually.

The rule matches only the S9+ HiFi speaker and headphone outputs. It leaves the
microphone, USB audio, mixer volumes and default output selection alone.
Existing WirePlumber overrides can change the effective settings.

On an older working PipeWire installation, copy [the rule](../scripts/build/51-star2lte-pipewire.conf)
to `~/.config/wireplumber/wireplumber.conf.d/` and run
`systemctl --user restart wireplumber.service` as the playback user.
Skip this step on the full PipeWire image.
