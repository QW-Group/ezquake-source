# Targeted multicast in QuakeWorld

QuakeWorld QuakeC mods can check `checkextension("FTE_QC_MULTICAST")`.
PR2 mods must request API 18 or later to use these modes. The server
discards PR2 multicast calls during `GAME_INIT` because the mod has yet
to return its API version.

Set `msg_entity` to a spawned client, assemble the complete command with
`MSG_MULTICAST`, then call `multicast` once. The origin is ignored.

For all mods, the server ignores an empty multicast buffer before
checking the mode. Even an unknown mode sends nothing and adds no MVD
or QTV record in this case. With data in the buffer, an unsupported
mode raises a server error.

| Mode | Value | Delivery | Recipients | MVD and QTV |
| --- | --- | --- | --- | --- |
| `MULTICAST_ONE` | 6 | Unreliable | Target and tracking spectators | Target POV |
| `MULTICAST_ONE_R` | 7 | Reliable | Target and tracking spectators | Target POV |
| `MULTICAST_ONE_NOSPECS` | 9 | Unreliable | Target only | None |
| `MULTICAST_ONE_R_NOSPECS` | 10 | Reliable | Target only | None |

For example, to display a message to the player and anyone watching them:

```quakec
msg_entity = self;
WriteByte(MSG_MULTICAST, 26); // svc_centerprint
WriteString(MSG_MULTICAST, "Ready");
multicast('0 0 0', MULTICAST_ONE_R);
```

Keep the total written to `MSG_MULTICAST` within **1450 bytes**. Exceeding
this limit causes a server error before `multicast` runs.

Reliable delivery reserves one extra byte per recipient, so a 1450-byte
buffer can carry a complete command of at most **1449 bytes**. Smaller
client buffers lower this limit. The server skips recipients whose empty
buffer cannot fit the command plus the reserved byte. A 1450-byte
`MULTICAST_ONE_R` command can therefore appear in MVD and QTV even when
no live client receives it.

An unreliable command that does not fit is skipped for that recipient.
An invalid target discards the command for everyone, including the recorder.

In QuakeWorld QuakeC and PR2, `MSG_ONE` is deprecated. Its individual
writes can cross reliable block boundaries. It still sends reliably to
the target alone and records the target POV.

## Compatibility

**QuakeWorld QuakeC mods that send hidden data using mode 7 must switch to
17 on this server.** Mode 7 now sends those bytes to the target and tracking
spectators.

To support both old and new ezQuake servers in QuakeWorld QuakeC, check
`cvar("sv_mod_extensions") & 2` before writing any hidden data. If the
HIDDEN flag is clear, skip the message. If it is set, use mode 17 when
`checkextension("FTE_QC_MULTICAST")` returns true and mode 7 on older
ezQuake servers where it returns false. The FTE extension alone advertises
only the four targeted modes and does not guarantee HIDDEN support.

NetQuake QuakeC processes `Write*(MSG_MULTICAST, ...)` through its
message converter, leaving the multicast buffer empty. For example,
`svc_print` queues a broadcast that a later `multicast()` call cannot
redirect or hide. NetQuake ignores `MSG_ONE` writes and returns false
for `checkextension("FTE_QC_MULTICAST")`.

The server sets `sv_mod_extensions` to 2 (HIDDEN) for QuakeWorld QuakeC
and PR2, and to 0 for NetQuake. PR2 API 16 and 17 retain hidden mode 7.
API 18 moves `MULTICAST_MVD_HIDDEN` to 17 and reserves 16 for
`MULTICAST_KTX1_EXT`.
Upgrade the server before installing an API 18 mod.
