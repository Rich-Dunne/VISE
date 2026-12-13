# VISE native console

Build with `VISE_BUILD_PLUGINS=ON` and place `vise-console.asi` in `plugins/`.
Use a VISE ABI 1.4+ host with keyboard, HUD drawing and script ticks. Keep
`profiles/natives.1.0.2.1.json` beside `profiles/1.0.2.1.json`. The console tries
the companion map first, then other native maps. Without a map, use raw hashes.

Press **~** (the backtick key, `VK_OEM_3`) to toggle. **Esc** closes. Type using
US key positions and Shift. **Tab** cycles native names, **Enter** queues a line,
**Up/Down** recall 64 commands and **Page Up/Down** scroll the output.

While the console is open it holds the game's input. VISE swallows the keys it
types with, `is_menu_open` reports `1` (so `vise-mnk` stops turning keys and
the mouse into pad input; the console adds a claim through
`vise_core_claim_menu_open`, counted alongside the menu's own state), the `xinput1_4` proxy hides the controller from the
game (through a counted `vise_xinput_claim_suppress` claim, so the menu's own
mask does not cancel it), and gameplay control actions are disabled. Runners that read the keyboard
and mouse themselves (Vodka polls `GetAsyncKeyState` and reads the mouse as raw
input) are held too: the runner executable's own `GetAsyncKeyState`,
`GetKeyState`, `GetKeyboardState` and `GetRawInputData` imports report no keys,
buttons or mouse motion, and mouse button and wheel messages for the game
window are dropped. Runners that read controllers through their own SDL3
(LarpCity, Vodka) see every gamepad at rest, including pads connected while
the console is open: SDL3 routes each export through its dynamic-API jump
table, and the console points the `SDL_GetGamepadButton` and
`SDL_GetGamepadAxis` entries at filters that report rest to calls from the
runner executable and pass every other caller through. SDL's mappings are not
touched, so VISE plugins that read the same pads (`vise-menu`) keep working.
SDL3 is kept loaded once filtered. An SDL3 built without its dynamic API is
left alone. VISE and its plugins
still read real keyboard and mouse input.

PlayStation pads that a runner reads directly over HID (ReVIctory; LarpCity
and Vodka without SDL3) read at rest too: the runner executable's `ReadFile`,
`GetOverlappedResult` and `GetOverlappedResultEx` imports rewrite DualSense and
DualShock 4 input reports (USB and Bluetooth, with the Bluetooth CRC kept
valid) to centred sticks, released triggers and no buttons. Other devices'
reads are untouched. Input is released once the key
that closed the console is up. If another VISE menu already held input when the
console opened, the console leaves that menu's state alone.

The console draws its own pointer. Drag the bottom edge to resize the console
between 20% and 95% of the screen height.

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
  `height_percent` sets the starting height (20–95). The output limit is
  1–256 lines.

```ini
toggle_vk=0xC0
log_calls=1
show_log=1
height_percent=42
max_output_lines=256
```
