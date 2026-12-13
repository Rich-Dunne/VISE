# VISE native console

Build with `VISE_BUILD_PLUGINS=ON` and place `vise-console.asi` in `plugins/`.
Use a VISE ABI 1.4+ host with keyboard, HUD drawing and script ticks. Keep
`profiles/natives.1.0.2.1.json` beside `profiles/1.0.2.1.json`. The console tries
the companion map first, then other native maps. Without a map, use raw hashes.

Press **~** (the backtick key, `VK_OEM_3`) to toggle. **Esc** closes. Type using
US key positions and Shift. **Tab** cycles native names, **Enter** queues a line,
**Up/Down** recall 64 commands and **Page Up/Down** scroll the output. Keyboard
callbacks observe input, so the game may also respond to those keys.

## Calling natives

```text
find player_ped
PLAYER::PLAYER_PED_ID
set player = me
ENTITY::SET_ENTITY_INVINCIBLE player true
set origin = pos
vars
hash adder
```

Names ignore case. An unqualified name must be unique. `find coords` shows
matching names, hashes and available signature hints. A raw call has the form
`0x123456789ABCDEF0 1 2.5 "hello"` (illustrative hash). Commands run on the next
script tick. Results show hex, signed 64-bit integer and low 32-bit float views.

| Expression | Meaning |
| --- | --- |
| `me`, `veh`, `pos` | Local ped cached per line, current vehicle, or ped coordinates. On 1.0.2.1 the vehicle query is `PED::GET_VEHICLE_PED_IS_USING`. |
| `$last`, `$_` | First raw return slot of the last successful explicit call. |
| `set x = <expr>`, `vars` | Save a typed value, then use `x` as an argument. Variable names are case-sensitive. |
| `-1`, `0xFF`, `true`, `false`, `2.0` | One integer, boolean or low-32-bit float slot. |
| `"hello world"`, `joaat("adder")`, `mm3("adder")` | Call-lifetime string pointer, 32-bit Jenkins hash or low 64 bits of MurmurHash3 x64-128. |
| `vec3(1, 2, 3)`, `pos` | Three separate float slots. For packed vector parameters supply the two packed cells explicitly. |
| `out:int`, `out:float`, `out:vec3` | Pass aligned scratch pointers and print signed 32-bit, float or XYZ values after return. |

Check the native signature before calling. The limit is 32 slots. Scarlett
entity handles occupy two slots. Incorrect types, counts or pointer lifetimes
can crash the game or change game state.

## Host log

The console also shows what VISE writes to `vise.log`: lines from the core,
from every plugin and from Luau `vise.log` calls, colored by level (`[ERROR]` red,
`[WARN]` amber, `[INFO]` blue, `[DEBUG]` and `[TRACE]` dim). Lines arrive while
the console is closed, so opening it shows recent activity, including startup.
`log off` hides new lines, `log on` shows them again and `log` reports the
current state. Host lines share the output limit with command results and are
not copied into `vise_console.log`.

On an ABI 1.7 host the console reads lines in-process through `read_log`.
Older hosts have no `read_log`, so the console follows `vise.log` beside the
`plugins/` directory instead, checking four times a second and starting with
the last 16 KB.

## Inspection and settings

- `peek 0x140000000 32` or `peek module+0x1000 16` dumps readable memory in hex
  and ASCII. Use `module` for the executable or a loaded module name. The default
  is 64 bytes, clamped to 1–256. Unreadable ranges are rejected.
- `hash text` prints both hashes. `help`, `history` and `clear` show syntax,
  list commands and clear scrollback respectively.
- Optional `plugins/vise-console.ini` defaults follow. Set `log_calls=0` to stop
  appending commands, results and dumps to `vise_console.log` beside the
  `plugins/` directory. Set `show_log=0` to start with host log lines hidden.
  The output limit is 1–256 lines.

```ini
toggle_vk=0xC0
log_calls=1
show_log=1
max_output_lines=256
```
