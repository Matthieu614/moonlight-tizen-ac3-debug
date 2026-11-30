# AVOC API inventory

This document records reusable AVOC API knowledge: function names, known argument metadata, return metadata, related proxy methods, and unresolved contract details. Entries may be partial. A name is worth recording even when its signature or behavior is not yet known.

Evidence is stated explicitly:
- **Native-name occurrence:** the name appears in the supplied library string inventory. This alone does not prove that it is exported or callable by third-party code.
- **Proxy metadata:** method names and logical input/output argument names are visible in the proxy-related inventory. These are not C types or complete D-Bus signatures.
- **Debug-format reference:** the name appears in an AVOC debug format string. This is evidence that the implementation refers to an operation, but does not by itself prove that a corresponding public symbol exists.

Do not infer argument types, accepted values, return-code meanings, availability, or behavior from names alone.

## AVOC name and daemon service

The target TV's systemd unit file `avocd-launcher.service` identifies AVOC as **AvoutputControl**. The retrieved unit file contains:

```ini
[Unit]
Description=AvoutputControl-launcher service
DefaultDependencies=no

[Service]
Type=simple
Environment=LD_USE_LOAD_BIAS=1
ExecStart=/usr/bin/avocd
Restart=always
RestartSec=2
NotifyAccess=all
```

This establishes the following facts about the target system:

- The service description identifies the component as **AvoutputControl**. In this project, AVOC is expanded as **Audio Video Output Control**. These are complementary forms: `AvoutputControl` is the spelling used in the systemd unit description, while **Audio Video Output Control** is the full expansion of the acronym.
- The launcher starts the daemon executable at `/usr/bin/avocd`.
- The service is configured as `Type=simple`.
- The daemon process is configured to be restarted whenever it exits, with a two-second delay before restart (`Restart=always`, `RestartSec=2`).
- The service sets `LD_USE_LOAD_BIAS=1` in the daemon's environment.
- `DefaultDependencies=no` and `NotifyAccess=all` are also present in the unit.

**Important distinction:** `RestartSec=2` is systemd's delay before restarting the `avocd` process after it exits. It is not evidence of a two-second delay or retry policy for individual AVOC API calls, nor does it explain the meaning of an AVOC return code such as `-2`.

The unit file names `/usr/bin/avocd` as the executable, but does not describe the daemon's internal implementation, its D-Bus methods, or the semantics of its return codes. Those require examination of the daemon binary and/or the relevant service implementation.

A separate `avocd.service` path was present in the extracted systemd unit whitelist, but an attempt to retrieve that file from the TV using `sdb pull` failed with an `unknown reason` error. Its contents and relationship to `avocd-launcher.service` therefore remain unverified. Do not infer its configuration from the launcher unit alone.

## Public AVOC C API register interpretation

**Correction to the earlier blanket rule:** the register convention previously inferred from the Game Mode wrappers must not be applied to every exported AVOC function. The newly examined Cloud Game Mode and Low Input Lag wrappers demonstrably consume their first public argument in `r0`, while the Game Mode getter uses a different wrapper layout (its `save_type` and output pointer are consumed from `r1` and `r2`). The AVOC library therefore cannot be treated as having one universal incoming-register pattern based on a single family of functions.

For every function, reconstruct the public C arguments from that function's own entry-point data flow:
- Identify which incoming registers are read before being overwritten.
- Trace each value into the synchronous proxy call and any output-pointer store.
- Distinguish the final C return value from incoming arguments and internal proxy-call temporaries.
- Do not infer the argument count from the D-Bus tuple alone.
- Record any unusual or function-family-specific ABI explicitly.

The conventional ARM AAPCS register order is a useful baseline, but the actual wrapper instructions are the evidence. In particular, the Cloud Game Mode and Low Input Lag prototypes documented below are based on their own direct register use and must not be forced into the earlier Game Mode-specific mapping.

## Game Mode

### Native functions

| Function | Known information |
|---|---|
| `avoc_set_game_mode` | Setter with a two-argument C interface: `save_type`, `mode`. Under the project's AVOC public-API register interpretation rule, `save_type` and `mode` correspond to `r1` and `r2`, respectively; `r0` is the function's return code. A later value observed during disassembly belongs to the internal call/stack path used to reach the D-Bus proxy and is not a third public C parameter. See the corrected cross-library ABI discussion below. |
| `avoc_get_game_mode` | Getter. Proxy metadata: input `save_type`; outputs `mode`, `ret`. |
| `avoc_check_game_mode` | Check operation. Proxy metadata: no input arguments observed; output `ret`. |
| `avoc_set_game_mode_by_source` | Setter by source. Proxy metadata: inputs `save_type`, `source`, `game_mode`; output `ret`. |

### Proxy method metadata

| Proxy method | Inputs | Outputs |
|---|---|---|
| `set_game_mode` | `save_type`, `mode` | `ret` |
| `get_game_mode` | `save_type` | `mode`, `ret` |
| `check_game_mode` | None observed | `ret` |
| `set_game_mode_by_source` | `save_type`, `source`, `game_mode` | `ret` |

These are logical argument names. The Game Mode D-Bus/GVariant tuple types are documented below; the accepted values and semantics of `save_type`, `mode`, `source`, and `game_mode` have not been fully established.

### Experimental C signature reference

The public [WMP Tizen 5.0 implementation](https://github.com/WMP/moonlight-tizen50/blob/608e2e98540c1202786aed3df8bf910f7cbb947d/mlclient/engine_avoc.c) declares:

```c
typedef int (*avoc_set_game_mode_fn)(int save_type, int mode);
```

It calls the function with `save_type=1` and `mode=1` to enable or `mode=0` to disable. Its source comment associates `save_type=1` with saving/restoring by source. These calls document the two-argument interface used by an independent implementation and are consistent with the examined ARM libraries. The argument semantics are supported by the proxy method metadata and implementation evidence below.



### Cross-library ARM ABI verification (corrected conclusion)

The exported `avoc_set_game_mode` entry point was disassembled from three ARM libraries:

- `libavoc.so` from the Tizen 5.0 emulator used with the WMP Moonlight Tizen 5.0 reference.
- `libavoc.so` from the Tizen 6.0 emulator.- `libavoc.so` extracted directly from the Samsung UE50AU7172 TV.

The three implementations exhibit the same two-argument public C interface. The caller supplies `save_type` and `mode`; these are the only two arguments in the exported function signature and are forwarded to `avoc_proxy_call_set_game_mode_sync`, which constructs the two-integer `SetGameMode(ii)` request. During disassembly, a third, final value/stack argument is visible deeper in the wrapper's internal call path. That value belongs to the internal proxy/D-Bus call sequence, not to the exported C entry point. It must not be added to the caller's function-pointer declaration or passed by Moonlight.

For the public AVOC C API mapping used in this investigation, the two public arguments `save_type` and `mode` correspond to `r1` and `r2`, respectively; `r0` carries the function's return code. The third/final value seen while tracing the wrapper's internal path is used by the internal proxy/D-Bus call; it is not an incoming argument to `avoc_set_game_mode` and must not be promoted to a public C parameter.

The correct function-pointer shape is `int (*)(int save_type, int mode)`. There is no leading placeholder and no third public argument. The extra final argument belongs exclusively to the internal call path toward the D-Bus proxy. This setter finding is independent of the getter ABI described in the following section; the getter has a different signature and must not be used to infer the setter's argument count.

This finding confirms the two-argument declaration used by the public WMP Tizen 5.0 implementation; it is not an older-ABI exception.

**Scope and remaining uncertainties:** this comparison establishes the relevant register convention only for the three libraries listed above. It does not prove that every Samsung model, firmware revision, Tizen release, or architecture uses the same convention. The argument positions are established by the examined wrapper/proxy flow; the semantic meaning of the first argument, the accepted values and meanings of the two operational arguments, the native return-value contract, and whether a call at a particular point in stream startup actually changes the TV's Game Mode state remain separate unresolved questions.

### Samsung UE50AU7172 ARM getter ABI and Game Mode state polling

The exported `avoc_get_game_mode` and `avoc_check_game_mode` wrappers were disassembled from the `libavoc.so` extracted directly from the Samsung UE50AU7172 TV. The corresponding synchronous proxy helpers were also disassembled.

#### `avoc_get_game_mode` native ABI

The verified public C function-pointer declaration is:

```c
typedef int (*avoc_get_game_mode_fn)(int save_type, int *mode);
```

The call shape is:

```c
int mode = -1;
int ret = get_game_mode(save_type, &mode);
```

The wrapper forwards `save_type` to `avoc_proxy_call_get_game_mode_sync` and copies the first reply field (`mode`) through the output pointer. The second reply field (`ret`) is handled separately as the AVOC method result.

**Important register/return-value clarification for future disassembly:** do not interpret `r0` as an additional public C parameter of `avoc_get_game_mode`. In this wrapper, `r0` is the function's return register: the integer result returned by the native function to its caller. The observed `-2` is this returned result, not an input argument and not the Game Mode state. The wrapper's epilogue loads its separately maintained result into `r0` (`ldr r0, [r7, #0xc]` at `0x465b16d8`); the output pointer carries `mode` independently. When tracing ARM instructions, distinguish the wrapper's incoming arguments, the internal proxy/D-Bus call values, the output value written through `mode`, and the final C return value in `r0`. Never add `r0` to the public function-pointer declaration on the basis of its use as the return register.

**Correction:** the previously documented `int reserved` argument and the leading-zero call were incorrect. The public getter has exactly two C arguments: `save_type` and the output pointer `mode`.

The proxy helper confirms that `GetGameMode` sends one integer (`save_type`) and extracts two integer reply fields in this order: `mode`, then `ret`. The native wrapper writes `mode` through the caller's pointer; it does not substitute the method's `ret` field for that value. The D-Bus method result and the state value must therefore be kept distinct.

The server-side `on_get_game_mode()` handler accepts `save_type` values 0 and 1 and rejects values greater than 1. The caller should use the appropriate save type for the setting being queried.

#### Meaning of the returned `mode` value on the target TV

For the Samsung UE50AU7172 target, the state interpretation used by this project is:

- `mode == 1`: Game Mode is enabled.
- `mode == 0`: Game Mode is disabled.

This is the state field to inspect when determining whether activation has taken effect. Do not use the separate `ret` result as the Game Mode state.

#### Activation polling strategy

After requesting Game Mode activation, query the state with `avoc_get_game_mode` and inspect the output `mode`:

1. If the query succeeds and `mode == 1`, consider Game Mode active and stop retrying.
2. If the query succeeds and `mode == 0`, Game Mode is still inactive; another activation attempt may be made, subject to the integration's retry limit/timing.
3. If the query itself fails, treat the state as unknown. Do not interpret a failed query as `mode == 0` and do not claim that the TV has confirmed the disabled state.

This replaces blind periodic activation retries with retries gated by the state reported by AVOC. The retry limit, interval, and exact stream-startup hook are integration policy and are not established by this ABI analysis.

#### `avoc_check_game_mode` is not the state getter

The ARM wrapper takes no caller-supplied arguments and calls `avoc_proxy_call_check_game_mode_sync`. That proxy method has an empty request tuple and a one-integer reply tuple. Its reply field is `ret`; it does not provide the `mode` state used above. It is therefore not a substitute for `avoc_get_game_mode` when polling whether Game Mode is enabled.

### Native wrapper control flow (Tizen 6.0 x86 build)

Disassembly of the three native Game Mode entry points establishes the following wrapper behavior:

| Function | Proxy operation | Arguments forwarded by the native wrapper | Output handling |
|---|---|---|---|
| `avoc_set_game_mode` | `avoc_proxy_call_set_game_mode_sync` | The two public C arguments (cdecl offsets `[ebp+0x8]` and `[ebp+0xc]`) | Returns a local result value populated through the proxy-call dispatch path. |
| `avoc_get_game_mode` | `avoc_proxy_call_get_game_mode_sync` | The two public C arguments: `save_type` and `mode` output pointer | Forwards `save_type`; copies the proxy-provided `mode` value through the output pointer; returns a separate result value. |
| `avoc_check_game_mode` | `avoc_proxy_call_check_game_mode_sync` | No incoming arguments are read or forwarded | Returns a local result value populated through the proxy-call dispatch path. |

The public getter declaration is `int (*)(int save_type, int *mode)`: its two C arguments are the `save_type` input and the `mode` output pointer. There is no leading `reserved` argument. This getter-specific ABI must not be confused with `avoc_set_game_mode`, whose two arguments are `save_type` and `mode` values.

All three functions call `avoc_init_gdbus_connections` before obtaining the proxy and making a synchronous proxy call. If initialization returns nonzero, each function follows an error path that returns `-7` (`0xfffffff9`). Their result locals are initialized to `-1` before the proxy-call path; the final meaning of that value, and the values written by the dispatch helper, are not yet established.

The **Tizen 6.0 x86 getter** has the public two-argument C interface `int avoc_get_game_mode(int save_type, int *mode)`. The proxy operation has one input (`save_type`) and returns `mode` plus the separate AVOC result. Stack-frame offsets must be interpreted consistently with this verified public declaration; they do not introduce a third argument.

The x86 disassembly also exposes the internal stack arguments used along the wrapper-to-proxy/D-Bus path. In particular, the third/final value visible at that internal call boundary is not a third public `avoc_set_game_mode` C parameter. The exported setter remains a two-argument function; its internal proxy call serializes the two operational integers into `SetGameMode(ii)`. The getter has its own distinct pointer-bearing interface, described above.

The native C interface must not be confused with internal wrapper-to-proxy call frames. `avoc_set_game_mode` accepts two C arguments and the proxy method serializes those two integers as `SetGameMode(ii)`. Extra values visible in an internal stack frame are not additional public parameters.

Accordingly, the two-argument function pointer used by the Tizen client is consistent with the examined ARM implementations and the independent WMP implementation. The third value previously inferred from the disassembly is not a third setter parameter. Firmware-specific symbol availability and runtime behavior still require device validation, but the setter's public C signature is two arguments.

This disassembly confirms wrapper control flow and argument forwarding. The public C argument lists are established above; the exact semantic range of accepted values and the meaning of proxy return codes remain separate questions. The D-Bus/GVariant signatures are described in the server-side analysis below.

### Server-side Game Mode implementation

The server-side implementation contains a separate orchestration function:

```cpp
int avocd_set_game_mode(
    _AvocService* service,
    AvocData* data,
    avoc_game_mode_e requested_mode,
    avocd_game_mode_type_e game_mode_type,
    avoc_save_type_e save_type
);```

The function coordinates AVE Game Mode state with picture, sound, and other TV settings. Its normal observed epilogue returns `0`; this is distinct from the AVE operation and from any D-Bus method result.

#### AVE Game Mode operation

In the general path, the requested mode is normalized to a boolean-like integer before calling:

```cpp
avocd_ave_set_game_mode(int mode);
```

The value passed to AVE is `0` when the requested mode is zero and `1` when it is nonzero. The original enum value is therefore not necessarily forwarded unchanged.

This AVE call is only one part of the server-side operation. Other paths and settings updates are coordinated by `avocd_set_game_mode()`; calling the AVE function alone is not established as equivalent to the complete server-side behavior.

#### Common picture and sound application path

The common application path performs the following operations:

1. Determine a picture mode:
   ```cpp
   tztv_picture_mode_e avocd_determine_game_picture_mode(
       AvocData* data,
       avocd_game_mode_type_e game_mode_type
   );
   ```
2. Read the current sound mode with `AVOC_audio_get_sound_mode(data, &sound_mode, 1)`.
3. Read the game surround-sound value with `avocd_get_game_surround_sound(data, &surround, 1)`.
4. Apply it with `avocd_set_game_surround_sound(service, data, surround, 1)`.
5. Apply the selected picture mode with `avocd_set_picture_mode(service, data, picture_mode, 1)`.

The two setters in steps 4 and 5 use `save_type=1`, rather than forwarding the `save_type` argument of `avocd_set_game_mode()`.

After picture-mode application, the function checks the previously read sound mode using:

```cpp
bool avocd_check_special_view_sound_mode(
    avoc_audio_sound_mode_e sound_mode
);
```

When this check is true, the observed path additionally:
- Restores the previously read sound mode with `avocd_audio_set_sound_mode(service, data, sound_mode, 1)`.
- Gets the Low Input Lag value using `avocd_get_low_input_lag_mode(data, source, requested_mode)`.
- Applies that value using `avocd_set_low_input_lag_mode(data, source, value)`.
- Calls `avocd_update_HGiG_mode(service, data)`.
- Calls `avocd_set_film_mode(data, film_mode, 1)`.

The Low Input Lag getter receives the original requested mode. The boolean-like result is zero-extended before being passed to the setter. The film-mode value is prepared by an earlier branch; its enum semantics are not established here.

If the requested mode differs from the previous mode tracked by the function, it emits D-Bus event identifier `0x0D` through `avocd_dbus_send_event()`. The event payload contract is not established.

#### Requested-mode branches and setting selection

The following control-flow facts are established by the server-side implementation:

- For `requested_mode == 0`, the function reads DB setting `0x36` using the incoming `save_type`, checks HDR state, sets the local `game_mode_type` argument to zero, and joins the shared mode-configuration path.
- In the picture-mode conversion path, SDR content is passed through `_avocd_convert_sdr_picture_mode(tztv_picture_mode_e)`; HDR content uses the corresponding HDR conversion helper.
- A conditional persistence path is reached when the requested mode satisfies `(requested_mode & ~2) == 1` (the observed integer cases are 1 and 3), volatile setting `0x34` is nonzero, and the current source field equals `3`. It writes the converted picture mode to DB setting `3` when `game_mode_type == 0`, or setting `5` when `game_mode_type` is nonzero. The incoming `save_type` is forwarded to this write.
- For `requested_mode == 1`, one branch checks the field at offset `0xAC` in `AvocData`. If it equals `1`, the function copies DB setting `0x44` to DB setting `0x45`, using `save_type=1`. Otherwise it reads the current picture mode through `avocd_get_picture_mode(data, &picture_mode, 1)` and continues through conditional previous-picture-mode handling.
- The previous-picture-mode path calls `avocd_can_pmode_be_stored_in_prev_pmode(picture_mode)`. If true, it reaches a separate setting-write path; the exact setting identifier depends on values prepared by the preceding branch and is not generalized here.
- A separate path calls `avocd_update_wide_gaming(data, source, requested_mode)`. Its broader gating conditions and setting side effects are not fully established.
- Another conditional path calls `_avocd_detect_gmp_condition_in_resolution(data, &condition)`; the effect of its result on the full mode transition is not fully established.

The numeric setting identifiers above are recorded as observed. Their individual user-facing names and semantic meanings are not established by these call sites.

#### Special Game Mode branches: PC picture modes, AI Tech Mode, and Film Maker Mode

Further control-flow analysis establishes these additional branches within `avocd_set_game_mode()`:

- In the previous-picture-mode path, when the incoming `game_mode_type` is nonzero and the previously read setting value is zero, the function checks the current picture mode with `avocd_is_pc_picture_mode(tztv_picture_mode_e)`. If that check is true, it also checks `avocd_is_game_picture_mode_group(tztv_picture_mode_e)`. When the PC-picture-mode check is true and the Game-Picture-Mode-Group check is false, it writes the current picture mode to a DB setting identifier prepared by the preceding branch, using `save_type=1`. The setting identifier is branch-dependent and is not generalized here.
- If the PC-picture-mode check is false, or the picture mode belongs to the Game Picture Mode group, execution follows the ordinary common application path instead.
- A separate previous-picture-mode path calls `avocd_can_pmode_be_stored_in_prev_pmode(picture_mode)`. When true, it writes the picture mode to the previously prepared DB setting identifier with `save_type=1`. The exact identifier remains dependent on the preceding branch.
- When the `AvocData` field at offset `0xAC` equals `1`, the function reads DB setting `0x44` with `save_type=1` and writes that value to DB setting `0x45`, also with `save_type=1`. This path then rejoins the picture-mode retrieval and selection flow.

For the configuration-7 branch:

1. The function reads DB setting `0x60` with `save_type=1).
2. It reads volatile setting `0x34` and calls `avocd_get_ai_illumination(AvocData*, int*)`.
3. If both the volatile setting and the returned AI-illumination output are nonzero, it calls:
   ```cpp
   avocd_set_ai_tech_mode(service, data, true);
   ```
   It then joins the Film Maker Mode/audio path.
4. Otherwise, it calls `avocd_check_filmmaker_mode_on(AvocData*)`.
   - If true, it joins the Film Maker Mode/audio path.
   - If false, it reads DB setting `0x45) and joins the common picture/surround application path.

The Film Maker Mode/audio path performs:

```cpp
avocd_set_filmmaker_mode(service, data, value);
avocd_audio_set_sound_mode(service, data, sound_mode, 1);
```

The `value` passed to `avocd_set_filmmaker_mode()` and the `sound_mode` passed to the audio setter are prepared earlier in the function. The audio setter uses `save_type=1). If the requested mode differs from the previously tracked mode, the path emits event `0x0D) through `avocd_dbus_send_event()`; otherwise it returns through the normal epilogue. This path does not pass through the common Picture Mode/surround application sequence shown above.

#### Low-frequency dimming (LFD) Game Mode path and HDR-dependent picture selection
The configuration-7 branch delegates to:

```cpp
int avocd_set_game_mode_lfd(
    _AvocService* service,
    AvocData* data,
    avoc_game_mode_e requested_mode,
    avoc_save_type_e save_type
);
```

The helper reads DB setting `0x38` using the incoming `save_type`. This value is the previously stored mode used by the helper's change and restoration decisions; it is not an independent flag.

- If the previous value equals `requested_mode` and the `AvocData` field at offset `0x20` equals `6`, the helper takes a special path that calls `_avocd_detect_gmp_condition_in_resolution(data, &condition)`. When the returned condition is true, it calls `avocd_update_vrr_smc_state(data, source, requested_mode)` and follows the associated special path.
- Otherwise, it writes the requested mode to DB setting `0x36`, using the incoming `save_type`. For requested mode zero, the local requested mode is changed to one before the AVE operation.
- The helper reads DB setting `0x38` with `save_type=1`, calls `avocd_ave_set_game_mode(mode)`, and compares the requested/normalized mode with the previously read value. When they differ, it writes setting `0x38` with `save_type=1` and calls `avocd_set_secaudio_info(data)`.
- When requested mode is zero and the previous value in setting `0x38` is nonzero, it restores, in order: sound mode from setting `0x60`, Picture Mode from setting `0x04`, Film Mode from `0x44`, RGB Only from `0x46`, and Digital Clean View from `0x113`. The reads use `save_type=1`; the corresponding application calls use the observed zero-valued flags/arguments.
- A changed-mode path emits event identifier `0x0D`. The helper's observed normal return value is zero.

#### VRR and Game Motion Plus state coordination

The LFD path and other Game Mode paths call the server helper:

```cpp
avocd_update_vrr_smc_state(
    AvocData* data,
    tztv_source_e source,
    avoc_game_mode_e requested_mode
);
```

The helper first checks Game Mode subfeature identifiers `1` and `2` independently through `avocd_check_game_feature_support()`. In the observed control flow:

- If both subfeatures are unsupported, the helper returns without calling either AVE state-update operation.
- When subfeature `1` is supported, the observed reset path calls `avocd_ave_api_set_vrr_mode(0)`.
- When subfeature `1` is unsupported but subfeature `2` is supported, the observed reset path calls `avocd_ave_api_update_game_motion_plus(0, 0, 0, 0)`, then writes zero to volatile setting `0x1E`.
- For `requested_mode != 1`, the four arguments prepared for the Game Motion Plus update are initialized to zero before this reset path.

For `requested_mode == 1`, the helper additionally calls `avocd_check_smooth_motion_control(data)`:

- Return value `1` enters a path that retrieves source-specific Smooth Motion Control settings, each with `save_type=1`:
  - `avocd_get_smooth_motion_control(data, source, &value, 1)`
  - `avocd_get_smc_blur_reduction(data, source, &value, 1)`
  - `avocd_get_smc_judder_reduction(data, source, &value, 1)`
- In that path, the code tests the retrieved Smooth Motion Control value. A nonzero value calls `avocd_get_smc_led_clear_motion(data, source, &value, 1)`; the subsequent control flow re-tests the Smooth Motion Control value. The complete intended loop/termination condition has not been established from this fragment, so no behavior should be inferred for the LED Clear Motion value.
- A nonzero return other than `1` exits the helper.
- Return value `0` leads to checks of volatile settings `0x20` and `0x25`. A nonzero value from setting `0x20` selects a separate diagnostic/early-return path (the helper returns `1` there). When setting `0x20` is zero, the setting-`0x25` test either reaches the reset path directly or reaches it after diagnostic logging.

The observed AVE operations associate subfeature `1` with the VRR setter path and subfeature `2` with the Game Motion Plus update path. This is a control-flow association, not a recovered public enum definition. The meanings of volatile settings `0x1E`, `0x20`, and `0x25`, the four Game Motion Plus arguments in non-reset paths, and the complete Smooth Motion Control/LED Clear Motion path remain unresolved. The `source` parameter is confirmed to be passed to the Smooth Motion Control getters; its use in the other paths is not established by the examined fragment.

For `requested_mode == 1`, the helper reads the current sound mode with `AVOC_audio_get_sound_mode(data, &sound_mode, 1)` and checks it with `avocd_check_special_view_sound_mode(sound_mode)`. The observed paths then restore the sound mode through `avocd_audio_set_sound_mode(service, data, sound_mode, 1)`. When the special-view check is false, the current sound mode is first written to DB setting `0x60` with `save_type=1`.

The helper reads DB setting `0x03` using the incoming `save_type`. Unless its value is in the inclusive range `0x20012`–`0x20013`, that value is copied to DB setting `0x04`, also using the incoming `save_type`. It then checks the effective HDR state through:

```cpp
bool avocd_hdr_meta_is_hdr_mode(AvocData* data);
```

The HDR result directly selects the Picture Mode applied by `avocd_set_picture_mode()`:

| HDR state at the time Game Mode is applied | Picture Mode value |
|---|---:|
| HDR active | `0x20013` |
| HDR inactive | `0x20012` |

The selected Picture Mode is applied with the incoming `save_type`. Both branches then call `avocd_set_film_mode(data, 0, 0)`, `_AVOC_set_rgb_only_mode(data, 0, 0, 0)`, and `avocd_set_digital_clean_view(data, 0, 0)`.

**Streaming-client integration implication:** this AVOC path selects its Picture Mode from the HDR state that exists when Game Mode is applied; it does not establish that a later HDR transition will cause the selection to be revisited. A client that enables HDR for a stream should therefore defer its Game Mode request until the player has received video and completed the corresponding display-mode transition. If the stream is SDR, Game Mode can be applied after the player has established the SDR display mode. This is an integration-ordering inference from the observed server behavior, not a documented AVOC callback or synchronization API; the player event that guarantees completion still needs to be identified.

When `requested_mode == 2`, the outer `avocd_set_game_mode()` function reads volatile setting `3`. If it is zero, execution joins the `requested_mode == 0` path. If nonzero, it changes the local `game_mode_type` argument to `1` and joins the main mode-configuration path.

In another branch, `avocd_update_wide_gaming(data, source, requested_mode)` is called before continuing through the surrounding mode-transition flow. Its complete gating conditions and side effects remain unresolved.

The numeric setting identifiers and structure-field offsets in these observations are implementation evidence only; their user-facing names and semantic meanings are not established.

#### Related server-side Game Mode helpers

The following helpers have been identified in the server implementation:

| Function | Confirmed behavior |
|---|---|
| `avocd_set_game_mode_by_source(AvocData*, tztv_source_e, avoc_game_mode_e, avoc_save_type_e)` | Requires the source to satisfy `(source & 0xff0000) == 0x80000`; otherwise returns `-1`. For a valid source, first writes DB value `0x103` for that source. If it is the current source, it also writes setting `0x103` through the current-source DB setter using the supplied `save_type`. For a non-current source and game-mode values 1 or 2, it checks UHD Color Mode and enables it if the retrieved value is zero. The observed valid-source paths return `0`; setter/getter results are not used to determine that return. |
| `avocd_determine_game_picture_mode(AvocData*, avocd_game_mode_type_e)` | Returns a `tztv_picture_mode_e`. Selects a base mode using `game_mode_type`, volatile setting `3`, HDR state, Game Mode subfeature `4`, and (when that subfeature is supported) volatile settings `0x42` and `0x43`. Observed constants include `0x1000B`, `0x70002`, `0x60006`, `0x60007`, `0x50010`, `0x70005`, `0x70006`, and `0x70007`. The symbolic names and semantics of these values and volatile settings are unknown. |
| `avocd_get_game_mode(AvocData*, avoc_game_mode_e*, avoc_save_type_e)` | Writes the mode through the output pointer and returns a separate status value. Its selection logic depends on model configuration, DB setting `0x36` or `0x39`, volatile setting `3`, and in some paths DICOM or Picture Mode state. Some paths normalize the output to `0` or `1`; a Picture Mode value of `0x20003` produces output `1`. |
| `avocd_get_picture_mode(AvocData*, tztv_picture_mode_e*, avoc_save_type_e)` | Reads DB setting `3`, `5`, or `0x132`, selected by model configuration `7`, volatile setting `0x2F`, and volatile setting `3). Copies the setting value to the output pointer and returns `0` in the observed paths. |
| `avocd_save_picture_mode_into_db(AvocData*, tztv_picture_mode_e, avoc_save_type_e)` | Writes Picture Mode to DB setting `3`, `5`, or `0x132`, using the same selection conditions as `avocd_get_picture_mode()`. For setting `0x132`, values outside `0x5000C`–`0x5000F` are replaced with `0x5000D`. The supplied `save_type` is forwarded to the DB setter. |
| `avocd_check_multiview_picture_mode(tztv_picture_mode_e)` | Returns true only for values in the inclusive range `0x5000C`–`0x5000F`. |
| `avocd_check_dynamic_black_eq(AvocData*)` | Checks Game Mode subfeature `3). Returns `2` when unsupported; otherwise gets Game Mode with save type `1` and returns `1` if the resulting mode is `1`, or `0` otherwise. |
| `avocd_set_dynamic_black_eq(AvocData*, int, avoc_save_type_e)` | When the check above returns `1`, stores the supplied value in DB setting `0x115`; otherwise calls the imported `avocd_ave_api_set_dynamic_black_eq(int)`. |
| `avocd_get_dynamic_black_eq(AvocData*, int*)` | When the check above returns `1`, reads DB setting `0x115` with save type `1`; otherwise writes zero to the output pointer. Returns `0` in both observed paths. |

The return values of `avocd_check_dynamic_black_eq()` are recorded as observed control values; their symbolic meanings are not established.

#### Handler behavior

The D-Bus `on_set_game_mode()` handler validates its first integer method argument against `0` and `1), and validates the requested mode with `avocd_data_check_boundary(data, 0x36, requested_mode)`. A failed validation returns service result `-2). A further rejection occurs when custom feature flag `13` is true, the current source is `0x80004`, and requested mode is `2). The successful path calls `avocd_set_game_mode_by_source()` and then the server-side `avocd_set_game_mode()` orchestration function. The complete enum and boundary-table semantics remain unknown.

The D-Bus `on_get_game_mode()` handler accepts save-type values `0` and `1`; values greater than `1` are rejected with `-2`. It calls `avocd_get_game_mode()`. An unchanged output sentinel is treated as an error and converted to result `-1). If a subsequent getter returns mode `2`, the handler overrides its main result with `2). The handler's own return value is separate from the method result.

### Related proxy and signal names
- `avoc_proxy_call_set_game_mode`
- `avoc_proxy_call_set_game_mode_sync`
- `avoc_proxy_call_set_game_mode_finish`
- `avoc_proxy_call_get_game_mode`
- `avoc_proxy_call_get_game_mode_sync`
- `avoc_proxy_call_get_game_mode_finish`
- `avoc_proxy_call_check_game_mode`
- `avoc_proxy_call_check_game_mode_sync`
- `avoc_proxy_call_check_game_mode_finish`
- `avoc_proxy_call_set_game_mode_by_source`
- `avoc_proxy_call_set_game_mode_by_source_sync`
- `avoc_proxy_call_set_game_mode_by_source_finish`
- `avoc_proxy_complete_set_game_mode`
- `avoc_proxy_complete_get_game_mode`
- `avoc_proxy_complete_check_game_mode`
- `avoc_proxy_emit_game_mode_changed`

The library also contains the `game_mode_changed` signal name. Its payload and subscription contract are unknown.

### Synchronous proxy-call behavior and dispatch error handling

Disassembly of the Game Mode synchronous proxy helpers establishes this common call pattern:

- Build a request `GVariant` with `g_variant_new`.
- Cast the supplied object to `GDBusProxy`.
- Call `g_dbus_proxy_call_sync` with no `GCancellable` and timeout `-1`.
- If a reply `GVariant` is returned, extract reply fields with `g_variant_get` and release the reply with `g_variant_unref`.
- Return a boolean indicating whether a reply `GVariant` was returned. This boolean is distinct from the AVOC method's `ret` value extracted from the reply.

| Helper | Request arguments passed to `g_variant_new` | Reply outputs extracted with `g_variant_get` |
|---|---|---|
| `avoc_proxy_call_set_game_mode_sync` | Two incoming arguments | One output: the AVOC `ret` value |
| `avoc_proxy_call_get_game_mode_sync` | One incoming argument | Two outputs: the mode value and AVOC `ret` |
| `avoc_proxy_call_check_game_mode_sync` | No arguments | One output: the AVOC `ret` value |
| `avoc_proxy_call_set_game_mode_by_source_sync` | Three incoming arguments | One output: the AVOC `ret` value |

### Confirmed Game Mode GVariant signatures

The synchronous helpers pass the following literal format strings to `g_variant_new` and `g_variant_get`. This establishes the method tuple signatures and the order and types of their fields:

| Method | Request tuple | Reply tuple | Reply fields |
|---|---|---|---|
| `SetGameMode` | `(ii)` | `(i)` | `ret` |
| `GetGameMode` | `(i)` | `(ii)` | `mode`, `ret` |
| `CheckGameMode` | `()` | `(i)` | `ret` |
| `SetGameModeBySource` | `(iii)` | `(i)` | `ret` |

Each `i` is a 32-bit signed integer in the GVariant type system. Thus, `SetGameModeBySource` sends three integer fields, including `source`; it does not send a string field in this proxy method signature. The reply field order for `GetGameMode` is `mode` followed by `ret`, matching the order of the output pointers supplied to `g_variant_get`.

The helper disassembly also confirms the request argument counts: two for `SetGameMode`, one for `GetGameMode`, none for `CheckGameMode`, and three for `SetGameModeBySource`. The exact semantic meaning and accepted values of those integer fields remain unresolved.

The helpers pass timeout `-1`, `NULL` for `GCancellable`, and a caller-provided `GError **` to `g_dbus_proxy_call_sync`.

The shared `avoc_dispatch_proxy_call_f` helper receives the proxy-call boolean, the `GError *`, and a pointer to the caller's integer result. Its observed result handling is:

- If the proxy-call boolean is true and the error pointer is `NULL`, it returns without changing the result.
- If the error pointer is non-NULL and the `GError.code` field equals `2`, it writes `-19` to the result.
- If the error pointer is `NULL` and the proxy-call boolean is false, it writes `-7` to the result.
- Other non-NULL error cases are logged and freed; this helper does not overwrite the result in the observed path.

The native Game Mode wrappers initialize their result local to `-1` before the proxy call. Therefore, in the observed control flow, an error case not explicitly mapped by the dispatcher can leave that initial value unchanged.

This dispatcher mapping concerns GDBus transport/error handling. It is separate from the AVOC `ret` integer decoded from a successful method reply. In particular, the observed dispatcher does not itself map a service reply value of `-2`; such a value can pass through as the method's returned `ret` when a reply is successfully decoded. The meaning of any AVOC service return value remains unknown.

## Picture-mode settings reset

Disassembly of `avocd_db_utils_reset_picture_mode()` establishes two sequential SQL operations against the `SETTING` table. The SQL format strings and the arguments passed to `g_string_append_printf()` establish the following behavior.

### First operation: delete settings without a default

```sql
DELETE FROM SETTING
WHERE picture_mode NOT IN (0x10003, 0x10004, 0x60002, 0x60003)
  AND default_value = -1
  AND setting_id NOT IN (
      0x4E, 0x4F, 0x50, 0x51, 0x52,
      0x53, 0x34, 0x01, 0x5B
  );
```

This operation deletes rows whose `picture_mode` is not one of the four protected values, whose `default_value` is `-1`, and whose `setting_id` is not one of the nine protected identifiers.

### Second operation: restore settings with a default

```sql
UPDATE SETTING
SET current_value = default_value
WHERE picture_mode NOT IN (0x10003, 0x10004, 0x60002, 0x60003)
  AND default_value != -1
  AND setting_id NOT IN (
      0x4E, 0x4F, 0x50, 0x51, 0x52,
      0x53, 0x34, 0x01, 0x5B, 0x5D
  );
```

This operation copies `default_value` into `current_value` for rows whose `picture_mode` is not protected, whose `default_value` is not `-1`, and whose `setting_id` is not one of the ten protected identifiers.

### Execution and return behavior
- The delete operation runs first.
- A nonzero result from the delete operation is logged, but execution continues to the update operation.
- The update operation is then executed regardless of whether the delete operation succeeded.
- The function returns the result of the update operation; it does not return the delete operation's result.
- The two protected `setting_id` lists are not identical: `0x5D` is excluded by the update but not by the delete.

The numeric identifiers are recorded as observed. Their individual setting names and semantic meanings have not been established.

## Picture and video processing

The following native function names occur in the supplied library inventory:

| Area | Function names |
|---|---|
| Picture mode | `avoc_check_picture_mode`, `avoc_check_picture_mode_by_mode`, `avoc_set_picture_mode`, `avoc_get_picture_mode` |
| Apply picture mode | `avoc_check_apply_picture_mode`, `avoc_set_apply_picture_mode`, `avoc_get_apply_picture_mode` |
| Color tone | `avoc_check_color_tone_mode`, `avoc_set_color_tone_mode`, `avoc_get_color_tone_mode` |
| RGB Only | `avoc_check_rgb_only_mode`, `avoc_set_rgb_only_mode`, `avoc_get_rgb_only_mode` |
| Film mode | `avoc_check_film_mode`, `avoc_check_film_mode_by_mode`, `avoc_set_film_mode`, `avoc_get_film_mode` |
| Auto Motion Plus | `avoc_check_auto_motion_plus_by_mode` |
| Gamma configuration | `avoc_check_gamma_config_mode_by_mode` |
| Gamut | `avoc_check_gamut_mode_by_mode` |

No parameter types, accepted values, or return contracts are established for these functions by the available inventory.

## HDR, VRR, UHD color, and PC mode

| Area | Function names |
|---|---|
| HDR10+ | `avoc_check_hdr10_plus_mode`, `avoc_set_hdr10_plus_mode`, `avoc_get_hdr10_plus_mode` |
| HDR Plus | `avoc_check_hdr_plus_mode`, `avoc_set_hdr_plus_mode`, `avoc_get_hdr_plus_mode` |
| VRR | `avoc_check_vrr_mode`, `avoc_set_vrr_mode_info`, `avoc_get_vrr_mode_info` |
| UHD color | `avoc_check_uhd_color_mode`, `avoc_check_uhd_color_mode_by_source`, `avoc_set_uhd_color_mode`, `avoc_get_uhd_color_mode` |
| Extended UHD color | `avoc_set_extended_uhd_color_mode`, `avoc_get_extended_uhd_color_mode` |
| PC mode | `avoc_get_pc_mode` |

The UHD color debug-format references include `source`, `value`, and `save_type` in the setter, and `save_type` and `source` in the getter. A debug-format string is not a substitute for a verified function signature.

## Special picture modes

| Area | Function names |
|---|---|
| HGiG | `avoc_check_HGiG_mode`, `avoc_set_HGiG_mode`, `avoc_get_HGiG_mode` |
| Adaptive mode | `avoc_check_adaptive_mode`, `avoc_set_adaptive_mode`, `avoc_get_adaptive_mode` |
| Director mode | `avoc_check_director_mode`, `avoc_set_director_mode`, `avoc_get_director_mode` |
| DICOM | `avoc_check_dicom_mode`, `avoc_set_dicom_mode`, `avoc_get_dicom_mode` |
| Outdoor mode | `avoc_set_outdoor_mode` |
| Ambient mode | `avoc_set_ambient_mode` |
| Art mode condition | `avoc_set_art_mode_condition` |

## Sound and audio

| Area | Function names |
|---|---|
| Sound mode | `avoc_check_sound_mode`, `avoc_check_sound_mode_by_mode`, `avoc_set_sound_mode`, `avoc_get_sound_mode` |
| Sound mode by app | `avoc_set_sound_mode_by_app`, `avoc_set_return_sound_mode_by_app` |
| Surround mode | `avoc_check_surround_mode`, `avoc_get_surround_mode`, `avoc_set_surround_mode` |
| HD audio mode | `avoc_change_hd_audio_mode` |
| Concert system mode | `avoc_check_concert_system_mode`, `avoc_get_concert_system_mode`, `avoc_set_concert_system_mode` |

The debug-format strings provide additional audio-related name references:

| Operation | Name | Argument names visible in debug format |
|---|---|---|
| Dolby Digital compression | `avoc_get_dolby_digital_comp` | `save_type`; logged value as mode |
| Dolby Digital compression | `avoc_set_dolby_digital_comp` | `save_type`, `mode` |
| Equalizer | `avoc_get_equalizer` | `band`, `save_type` |
| Equalizer | `avoc_set_equalizer` | `band`, `value`, `save_type` |
| Seven-band equalizer | `avoc_set7band_equalizer` | `band`, `value`, `save_type` |
| Sound feedback | `avoc_get_sound_feedback` | `save_type` |
| Sound feedback | `avoc_set_sound_feedback` | `save_type`, `sound_feedback` |
| Wireless microphone | `avoc_get_wireless_mic` | `save_type` |
| Wireless microphone | `avoc_set_wireless_mic` | `on_off`, `save_type` |
| Dialogue clarity | `avoc_get_dialog_clarity` | `save_type` |
| Dialogue clarity | `avoc_set_dialog_clarity` | `on_off`, `save_type` |
| Audio delay | `avoc_get_delay` | `save_type` |
| Audio delay | `avoc_set_delay` | `value`, `save_type` |
| Auto volume | `avoc_get_auto_volume` | `save_type` |
| Auto volume | `avoc_set_auto_volume` | `mode`, `save_type` |
| Balance | `avoc_get_balance` | `save_type` |
| Balance | `avoc_set_balance` | `value`, `save_type` |

The names and argument labels in this table are **debug-format references**, not verified exported symbols or complete signatures. The logged integer format specifiers do not establish the underlying API types or valid value ranges.

## Other native-name occurrences

| Area | Function names |
|---|---|
| Enhancer active mode | `avoc_get_enhancer_active_mode`, `avoc_set_enhancer_active_mode`, `avoc_check_enhancer_active_mode` |
| Panorama mode | `avoc_get_panorama_mode`, `avoc_set_panorama_mode` |
| Welcome mode | `avoc_set_welcome_mode` |
| Shop mode notification/update | `avoc_update_on_shop_mode_changed` |
| Senior mode | `avoc_get_senior_mode`, `avoc_set_senior_mode`, `avoc_check_senior_mode` |
| Cube lighting mode | `avoc_get_cube_lighting_mode`, `avoc_set_cube_lighting_mode` |
| Wide gaming | `avoc_get_wide_gaming`, `avoc_set_wide_gaming` |
| Force FMM | `avoc_set_use_force_FMM` |
| Game surround sound | `avoc_get_game_surround_sound` |

For `avoc_get_wide_gaming`, the debug-format reference mentions `source` and `mode`. For `avoc_set_wide_gaming`, it mentions `source` and `mode`. For `avoc_set_use_force_FMM`, it mentions `val`, `source`, and `scaler_mode`. For `avoc_get_game_surround_sound`, it mentions `save_type` and a value. These are debug-format clues only.
## Proxy API naming pattern

The inventory contains proxy functions in these forms:

- `avoc_proxy_call_<method>`
- `avoc_proxy_call_<method>_sync`
- `avoc_proxy_call_<method>_finish`
- `avoc_proxy_complete_<method>`

The method-specific names observed cover the native operations listed above, including picture, sound, HDR, VRR, UHD color, PC, surround, HGiG, adaptive, director, DICOM, outdoor, ambient, film, RGB-only, and Game Mode operations. These are proxy-layer helpers, not interchangeable with the native `avoc_*` API.

The inventory also contains proxy emitters and change notifications:
- `avoc_proxy_emit_sound_mode_changed`
- `avoc_proxy_emit_concert_mode_changed`
- `avoc_proxy_emit_pc_mode_changed_value`
- `avoc_proxy_emit_pc_mode_changed`
- `avoc_proxy_emit_game_mode_changed`
- `avoc_proxy_emit_picture_mode_changed`
- `avoc_proxy_emit_hdr_mode_changed`

Related notification names include `sound-mode-changed`, `concert-mode-changed`, `pc-mode-changed-value`, `pc-mode-changed`, `game-mode-changed`, `picture-mode-changed`, and `hdr-mode-changed`. Payload and subscription contracts are not yet known.

## Managed API

The related managed AVOC library exposes these Game Mode wrappers:
- `avoc_managed_get_game_mode`
- `avoc_managed_set_game_mode`
- `avoc_managed_check_game_mode`

Their accessibility, initialization requirements, and permission requirements for third-party applications are not established.

## Functional areas without individual names established here

The following areas were part of the initial functional inventory, but the supplied symbol/string listing does not establish specific function names for them:
- Energy saving
- Eco Sensor
- Backlight
- Brightness

Do not invent names for these areas. Add them when identified.

## Unresolved API details

For the functions listed outside the limited Game Mode reference, the following remain unknown unless explicitly stated above:
- Whether each native-name occurrence is an exported dynamic symbol and callable by external code.
- Complete C prototypes, parameter types, order, pointer ownership, and constness.
- Complete D-Bus method signatures and GVariant types.
- Accepted enumerations, numeric values, ranges, and default values.
- Return types and the meaning of success, failure, and individual return codes.
- Required initialization, calling context, authorization, and permissions.
- Side effects, persistence behavior, source identifiers, and version/architecture availability.
- Signal payloads, callback contracts, and subscription requirements.

The names and partial argument clues are retained as useful starting points. They must not be treated as a complete API specification.

## Reusable local disassembly workflow

This section records the working environment and the commands to use for future AVOC investigations. Reuse this procedure instead of asking the operator to rediscover the tools and paths for each new disassembly.

### Working directory and available artifacts

Run the following commands from the directory containing the extracted AVOC library:

The workspace has included these relevant files (confirm they still exist before relying on them):

- `libavoc.so`: extracted AVOC shared library; the copy present during the November 2026 investigation was approximately 586 KB.
- `avoc.c`, `avoc.h`: generated/extracted AVOC source and header artifacts.
- `nm_output.txt`: previously captured symbol listing.
- `avoc_sections.txt`: previously captured ELF section information.
- `set_pm_proxy.txt` and `set_pm_literals.txt`: earlier proxy/literal investigation outputs.

For every new investigation, first establish which exact library is being examined. Record its origin (TV model, firmware/build, extraction date and extraction method), architecture, file size, and cryptographic hash. Do not assume that a library extracted from another TV or firmware has the same wrapper ABI.

Recommended initial capture:

```sh
cd <directory-containing-libavoc.so>
file libavoc.so
readelf -h libavoc.so
sha256sum libavoc.so
readelf -Ws libavoc.so > nm_output.txt
```

### Required disassembler and target

Use LLVM objdump with the explicit ARM Thumb target triple:

```sh
llvm-objdump -d --triple=thumbv7-linux-gnueabi libavoc.so
```

This is the preferred disassembly command for the ARMv7 Thumb AVOC library in this workspace. When capturing a complete listing for later inspection, redirect it to a file:

```sh
llvm-objdump -d --triple=thumbv7-linux-gnueabi libavoc.so > libavoc.thumbv7.disasm.txt
```

Do not silently substitute the host's default `objdump` architecture or omit the target triple. The explicit triple ensures that the instruction stream is decoded for the intended Thumb ARM target.

For a focused symbol listing, if the installed LLVM version supports the option:
```sh
llvm-objdump -d --triple=thumbv7-linux-gnueabi \
  --disassemble-symbols=avoc_get_game_mode libavoc.so
```

If symbol filtering is unsupported or the symbol is not present in the symbol table, disassemble the full library and locate the function using the symbol table, relocation/call references, strings, and surrounding proxy helper code. A missing exported symbol does not by itself prove that the implementation is absent.

### Symbol and ELF inventory

Before interpreting instructions, capture the ELF identity and symbol information:

```sh
file libavoc.so
readelf -h libavoc.so | grep -E 'Class:|Data:|Machine:|Type:'
readelf -Ws libavoc.so | grep -iE 'avoc_(get|check)_game_mode'
nm -D -C libavoc.so | grep -iE 'avoc_(get|check)_game_mode'
objdump -T libavoc.so | grep -iE 'avoc_(get|check)_game_mode'
strings -a -t x libavoc.so | grep -iE 'get_game_mode|check_game_mode'
```

Keep the raw command output with the investigation notes. If a command is unavailable, record that fact rather than treating an empty result as evidence that the symbol does not exist.

### Getter ABI verification checklist

For `avoc_get_game_mode`, the current working hypothesis—previously established by disassembly of a different Samsung UE50AU7172 library—is:

```c
int avoc_get_game_mode(int save_type, int *mode);
```

This must be independently checked against each newly examined binary. Under the public AVOC C API register interpretation rule used in this project, the expected public arguments are `r1 = save_type` and `r2 = mode output pointer`; `r0` is the function's success/error return code.

Trace the complete wrapper control flow and establish all of the following before confirming the prototype:

1. The entry point consumes `r1` as the `save_type` input.
2. The entry point preserves/uses `r2` as the output-pointer address, rather than as an ordinary integer value.
3. The wrapper writes the returned mode through that address (for example, a store based on the preserved pointer register).
4. The value written through the pointer is the first `GetGameMode` reply field (`mode`).
5. The separate AVOC method result (`ret`) is returned through the C function's `r0`, or otherwise trace exactly how the wrapper handles it.
6. The wrapper-to-proxy call's internal stack/register arguments are not mistaken for additional public C arguments.

Also inspect `avoc_proxy_call_get_game_mode_sync`: the previously examined implementation builds a one-integer request tuple and extracts two integer reply fields in the order `mode`, then `ret`. Verify this again in the current binary rather than assuming it is unchanged.

For `avoc_check_game_mode`, the prior UE50AU7172 analysis found a no-argument wrapper and a one-integer proxy reply. Treat that as a comparison point, not proof of the ABI or semantics in a different library.

### Evidence and reporting discipline

- Distinguish the native exported C wrapper, its synchronous proxy helper, the D-Bus/GVariant method tuple, and the server-side handler. They are separate interfaces.
- Do not infer C argument count from the number of values visible at an internal proxy call boundary.
- Do not infer the meaning of a return code from its numeric value alone. In particular, a service-level `ret` value must be distinguished from GDBus transport/dispatch errors.
- If the getter returns a nonzero error, treat the output `mode` as invalid/unknown unless the wrapper and handler establish otherwise. Do not interpret a default-initialized output variable as a confirmed TV state.
- Record the exact instruction addresses and relevant disassembly excerpts supporting each ABI conclusion, together with the library hash and device/firmware provenance.
- Keep hypotheses and unresolved behavior explicitly labelled. Do not promote findings from one TV/firmware to a universal Samsung AVOC contract.

## Cloud Game Mode — supplied `avocd` daemon binary

### Binary identity and scope

The uploaded file named `avocd` was examined directly. Its ELF metadata is:

| Property | Observed value |
|---|---|
| File | `avocd` |
| Format | ELF32, little-endian |
| Architecture | ARM, EABI5 |
| ABI | soft-float |
| Type | Executable (`ET_EXEC`) |
| Dynamic linking | Yes; interpreter `/lib/ld-linux.so.3` |
| Build ID | `13e5b9adcf5c89d8ed832942d02ad0058f31cc1b` |
| SHA-256 | `cf83f9da421be7a0cdd24f5f364856111a657d5cf1ae50dbde958bec5abc9a9a` |
| Size | 1,792,104 bytes |

The upload did not include TV model, firmware/build number, extraction date, or extraction method. Those provenance fields remain unknown. Findings below are therefore specific to this exact daemon binary and must not be generalized to every Samsung firmware.

The binary is stripped, but its dynamic symbol table retains the relevant implementation and generated D-Bus proxy symbols. The focused disassembly was produced with:

```sh
llvm-objdump -d --triple=thumbv7-linux-gnueabi --disassemble-symbols=<symbol> avocd
```

### D-Bus methods and tuple contracts

The daemon contains the interface name `org.tizen.tv.avoc.AvOutputControl` and the method names `SetCloudGameMode` and `GetCloudGameMode`. It also contains generated service/proxy helpers for both methods.

The server-side handlers establish the method input shapes:

| D-Bus method | Handler | Inputs observed | Completion outputs |
|---|---|---|---|
| `SetCloudGameMode` | `on_set_cloud_game_mode(..., int, AvocData*)` | One integer (`i`) | One integer result (`i`) |
| `GetCloudGameMode` | `on_get_cloud_game_mode(..., AvocData*)` | No input arguments (`()`) | Two integers (`ii`): cloud-mode state, then result |

The generated synchronous proxy helper symbols are:
- `avoc_service_call_set_cloud_game_mode_sync`
- `avoc_service_call_get_cloud_game_mode_sync`

The corresponding asynchronous helpers and completion functions are also present:
- `avoc_service_call_set_cloud_game_mode`
- `avoc_service_call_get_cloud_game_mode`
- `avoc_service_complete_set_cloud_game_mode`
- `avoc_service_complete_get_cloud_game_mode`

The set handler's one integer is passed in its fourth C++ argument register (`r3`); the get handler has no integer input. The get handler calls `avoc_service_complete_get_cloud_game_mode(service, invocation, value, 0)`, which establishes the two integer reply fields and their order. The set handler completes with a single zero result. This agrees with the method tuple shapes `(i) -> (i)` and `() -> (ii)`.

### Server-side state storage

The two handlers are particularly informative:

- `on_set_cloud_game_mode` at `0x000fb408` writes its integer input to DB setting `0x13A` using `avocd_data_set_db_setting_value(data, 0x13A, value, 1)`. It emits event identifier `0x1B` and completes the D-Bus method with result `0`.
- `on_get_cloud_game_mode` at `0x000fb4b4` reads DB setting `0x13A` using `avocd_data_get_db_setting_value(data, 0x13A, 1)`, then returns that value as the first output and `0` as the second output.
- The internal helper `avocd_get_cloud_game_mode(AvocData*, int*)` at `0x000fb3f0` performs the same DB read, writes the value through its output pointer, and returns C status `0`.

Consequently, the getter is not merely reporting the result of the last setter call: it reads the persisted/current AVOC DB setting. However, the examined getter path does not independently verify that the AVE or DRM hardware operation completed successfully. Treat it as confirmation of the Cloud Game Mode setting recorded by AVOC, not proof by itself of measured input latency or successful hardware application.

The set handler shown in this binary does not directly call the AVE or DRM functions. It stores the requested value and emits event identifier `0x1B`. The daemon contains separate AVE/DRM application paths, described in the second-pass analysis below, but this disassembly does not establish that event `0x1B` directly invokes those paths or prove the complete causal transition from this setter to hardware application.

### Video-pipeline and low-input-lag implementation

The daemon contains these implementation symbols:

| Symbol | Address | Size | Finding |
|---|---:|---:|---|
| `avocd_ave_set_cloud_game_info(int, int)` | `0x00093ca0` | 876 bytes | AVE cloud-game information path |
| `avocd_secvideo_set_cloud_game_inputlag_mode(avoc_cloud_game_inputlag_e)` | `0x0009a9f4` | 220 bytes | DRM/video input-lag mode path |
| `avocd_set_low_input_lag_mode(AvocData*, tztv_source_e, int)` | `0x000e14a4` | 994 bytes | Source-aware low-input-lag orchestration |
| `avocd_get_low_input_lag_mode(AvocData*, tztv_source_e, avoc_game_mode_e)` | `0x000e10d4` | 974 bytes | Low-input-lag state lookup |

The daemon imports `ave_api_set_cloud_game_info` and `secvideo_drm_set_input_lag_mode`. The latter import is versioned from `libsec-video-drm-helper.so.0`.

A debug format string in the AVE path explicitly documents the second argument as:
`mode(%d)(0:inpulag / 1:picture quality)`.
The same path logs `cloud_game_onoff` and `mode`. This establishes the meaning of the AVE helper's mode selector:
- `0`: input-lag mode
- `1`: picture-quality mode

The DRM helper logs both successful setting and failure of `secvideo_drm_set_input_lag_mode`. Its enum has values/branches that are not fully reconstructed here; do not assume its numeric values are identical to the AVE mode selector.

The source-aware low-input-lag helper checks system capability and source identity, and reads source-related AVOC state before applying changes. This is consistent with the daemon having a dedicated internal low-latency path rather than treating Cloud Game Mode as the ordinary HDMI Game Mode setter.

### Relationship to ordinary Game Mode and UNIPLAYER

The same daemon contains the ordinary Game Mode implementation and explicit UNIPLAYER handling:

- `_avocd_reset_game_mode_for_uniplayer` is present.
- A debug string explicitly logs `IS_SOURCE_UNIPLAYER(source)` together with `cloud_game_mode`.
- Other debug strings state that Cloud Game Mode can force a mode to be disabled and that, when Cloud Game Mode is enabled, the Game Mode getter's result is changed to `AVOC_GAME_MODE_ON_PIPELINE`.
- The daemon contains the source enum names `TZTV_SOURCE_UNIPLAYER`, `TZTV_SOURCE_UNIPLAYER_MAIN`, `TZTV_SOURCE_UNIPLAYER_SUB`, `TZTV_SOURCE_UNIPLAYER_SW`, and `TZTV_SOURCE_UNIPLAYER_UD`.

These strings and symbols establish that Cloud Game Mode is integrated with the UNIPLAYER/video-pipeline logic and affects the ordinary Game Mode result. They support using the Cloud Game Mode interface for an internal-player streaming scenario rather than assuming the HDMI-oriented `SetGameMode` route is appropriate.

The binary also contains the string `Cloud Game mode, force set disable` and a separate message indicating that the ordinary Game Mode return value is changed to `AVOC_GAME_MODE_ON_PIPELINE` when Cloud Game Mode is enabled. The exact branch conditions and all associated state transitions should be treated as implementation details still requiring focused control-flow tracing; the strings alone do not prove every runtime condition.

### Auto Motion Plus and reset behavior

The daemon contains Auto Motion Plus control helpers and a Cloud Game Mode reset log string (`reset cloud game mode`). The binary therefore has code paths for coordinating motion processing and Cloud Game Mode state. The evidence collected in this pass does not yet establish the exact Auto Motion Plus state transition or prove that every Cloud Game Mode activation unconditionally disables Auto Motion Plus. That stronger behavioral claim remains to be verified by tracing the relevant call sites and branches.

### Native client API status

This daemon binary is the server process, not `libavoc.so`. It confirms the D-Bus methods, server handlers, state storage, and pipeline implementation, but it does **not** by itself prove that the following client-side exported symbols exist in the target TV's `libavoc.so`:

```c
int avoc_set_cloud_game_mode(int onoff);
int avoc_get_cloud_game_mode(int *onoff);
```

These are the proposed client API declarations to verify independently against the matching `libavoc.so` symbol table and wrapper disassembly before adding them to `engine_avoc.c`. In particular, the D-Bus getter returns two integers (`onoff`, `return_value`), while a native C wrapper may expose the state through an output pointer and the method result through its C return value. The precise native wrapper ABI must be confirmed from `libavoc.so`, not inferred solely from the daemon's D-Bus signature.

### Implementation implications for Moonlight

1. Prefer the Cloud Game Mode client API for the internal Tizen player path; do not route this experiment through the existing ordinary Game Mode setter/getter.
2. Before coding, verify both proposed native symbols and their C prototypes in the exact `libavoc.so` shipped on the target TV.
3. On stream start, request Cloud Game Mode only after the player connection has successfully started, matching the existing post-`LiStartConnectionEx` AVOC integration point.
4. Query the Cloud Game Mode getter and log the state output separately from the native function's return code. Do not treat a successful setter return alone as proof that the state changed.
5. On normal stream teardown, request Cloud Game Mode off after releasing the video player, then query/log the resulting state if the getter remains available.
6. The independent WMP supervisor's crash/watchdog cleanup must eventually use the Cloud Game Mode off operation too; otherwise it may leave the new setting enabled after the worker process exits.
7. Do not interpret the getter's stored state as proof that the AVE and DRM low-latency operations succeeded. If hardware-level confirmation is needed, collect the daemon logs or trace the internal AVE/DRM result paths.

**Confirmed from this daemon:** the D-Bus interface shape, DB setting identifier `0x13A`, setter/getter handler behavior, AVE mode selector values, relevant AVE/DRM implementation symbols, and the integration with UNIPLAYER/Game Mode logic.

**Not yet confirmed from this daemon alone:** the client-side `libavoc.so` C ABI, exact DRM enum values, all Auto Motion Plus side effects, runtime permissions for third-party WMP processes, and measured input-latency improvement.


## Cloud Game Mode and Low Input Lag — client library `libavoc.so`

### Binary identity and provenance

The uploaded `libavoc.so` was examined directly. Its identity is:

| Property | Observed value |
|---|---|
| File | `libavoc.so` |
| Format | ELF32, little-endian shared object |
| Architecture | ARM, EABI5 |
| Dynamic linking | Yes |
| Stripped | Yes |
| Build ID | `29524124928a5dc9412591fcf9a6554b37647ccd` |
| SHA-256 | `8ba4c80f0335432d33eec39421899289a62adbc99dc19c3ebc06054c32b990ca` |
| Size | 599,916 bytes |

The upload did not include the TV model, firmware/build number, extraction date, or extraction method. Those provenance fields remain unknown. Do not assume this library is from the same firmware as the previously examined `avocd` daemon: the two artifacts have distinct build IDs, and no shared device/firmware provenance was supplied.

The library is stripped, but its dynamic symbol table retains the relevant exported native functions and generated proxy helpers. Focused disassembly was performed using:

```sh
llvm-objdump -d --triple=thumbv7-unknown-linux-gnueabi \
  --start-address=0x465a6e18 --stop-address=0x465a7020 libavoc.so
```

Use the Thumb target triple. The host-default disassembler mode does not correctly decode this ARM Thumb instruction stream.

### Confirmed native Cloud Game Mode C interface

Both public client symbols are present in the dynamic symbol table:

- `avoc_get_cloud_game_mode` — symbol value `0x465a6e19`, size 268 bytes.
- `avoc_set_cloud_game_mode` — symbol value `0x465a6f25`, size 252 bytes.

The verified function-pointer shapes for this exact library are:

```c
typedef int (*avoc_set_cloud_game_mode_fn)(int onoff);
typedef int (*avoc_get_cloud_game_mode_fn)(int *onoff);
```

#### `avoc_set_cloud_game_mode`

At entry `0x465a6f24`, the wrapper copies incoming `r0` into `r5` (`mov r5, r0`). That value is then forwarded as the integer input to the Cloud Game Mode synchronous proxy call. This establishes one public integer input, `onoff`; no second public input is evidenced.

The wrapper calls the generated Cloud Game Mode proxy path and returns an integer result in the C return register. The exact mapping of native return values to success/failure, and the accepted `onoff` values beyond the expected enable/disable use, are not fully established by this disassembly.

#### `avoc_get_cloud_game_mode`

At entry `0x465a6e18`, the wrapper copies incoming `r0` into `r5` (`mov r5, r0`), preserving it as the caller's output-pointer address. After the synchronous proxy reply is decoded, the wrapper stores the returned Cloud Game Mode state through that pointer (`str r3, [r5]` at `0x465a6e7c`).

This establishes one public pointer argument, `int *onoff`. It is not a no-argument C function, and the output state is not itself the C return value. The function separately returns an integer result. As with the setter, the complete native return-code semantics are not established here.

The corresponding exported generated proxy helpers are present:

- `avoc_proxy_call_get_cloud_game_mode_sync`
- `avoc_proxy_call_get_cloud_game_mode`
- `avoc_proxy_call_get_cloud_game_mode_finish`
- `avoc_proxy_complete_get_cloud_game_mode`
- `avoc_proxy_call_set_cloud_game_mode_sync`
- `avoc_proxy_call_set_cloud_game_mode`
- `avoc_proxy_call_set_cloud_game_mode_finish`
- `avoc_proxy_complete_set_cloud_game_mode`
- `avoc_proxy_emit_cloud_game_mode_changed`

The client wrapper evidence is consistent with the previously documented daemon-side D-Bus contracts: Set takes one integer, while Get has no D-Bus input and returns the state plus a separate method result. The C wrapper adapts that D-Bus reply to the output-pointer interface above. Keep the native C ABI, proxy API, and D-Bus tuple contract distinct.

### Confirmed native Low Input Lag status getter

The dynamic symbol table also exports:

- `avoc_get_low_input_lag_status` — symbol value `0x465a795d`, size 256 bytes.

Its verified function-pointer shape for this library is:

```c
typedef int (*avoc_get_low_input_lag_status_fn)(int *status);
```

At entry `0x465a795c`, the wrapper copies incoming `r0` into `r6` (`mov r6, r0`). After the proxy reply is decoded, it writes the returned status through that pointer (`str r3, [r6]` at `0x465a79b4`). This is a one-pointer getter; the output status is distinct from the C function's integer return value.

The generated proxy symbols `avoc_proxy_call_get_low_input_lag_status_sync`, `avoc_proxy_call_get_low_input_lag_status`, `avoc_proxy_call_get_low_input_lag_status_finish`, and `avoc_proxy_complete_get_low_input_lag_status` are present. The change-notification emitter `avoc_proxy_emit_low_input_lag_status_changed` is also exported.

**First-pass limitation (partly resolved below):** this section initially established only the getter ABI. The second-pass control-flow analysis below identifies the daemon's raw return values and their structural conditions. Their user-facing semantic labels and relationship to physical low-latency application remain unproven. No exported native `avoc_set_low_input_lag_status` symbol was found in this library's dynamic symbol table. Do not invent a setter or infer one from the getter.

### Ordinary Game Mode and motion-processing symbols in this library

The same dynamic symbol table contains the ordinary Game Mode functions:

- `avoc_set_game_mode`
- `avoc_get_game_mode`
- `avoc_check_game_mode`
- `avoc_set_game_mode_by_source`

It also contains these Auto Motion Plus functions:

- `avoc_get_auto_motion_plus`
- `avoc_set_auto_motion_plus`
- `avoc_check_auto_motion_plus`
- `avoc_check_auto_motion_plus_by_mode`

Generated proxy helpers for Auto Motion Plus operations are present, including `avoc_proxy_call_reset_auto_motion_plus` and its synchronous/finish forms. This library's dynamic symbol inventory does not show a corresponding exported native `avoc_reset_auto_motion_plus` function.

The presence of these exports establishes API availability in this exact binary, not the complete argument semantics or the runtime side effects of each operation. In particular, the exact interaction between Cloud Game Mode and Auto Motion Plus still requires tracing the relevant daemon call sites and runtime state transitions.

### Interpretation for Ultra Low Latency / internal-player streaming

Combining this client-library evidence with the previously documented `avocd` analysis gives a stronger, but still bounded, picture:

1. Moonlight can resolve a real exported client setter and getter for Cloud Game Mode in this exact `libavoc.so`; the proposed client ABI is no longer speculative.
2. The daemon examined earlier implements a dedicated Cloud Game Mode setting and a separate video-pipeline path involving `ave_api_set_cloud_game_info`, `secvideo_drm_set_input_lag_mode`, and source-aware low-input-lag helpers.
3. The daemon's AVE helper debug string defines selector `0` as input-lag mode and `1` as picture-quality mode. This is the AVE helper's mode selector; it must not be confused with the Cloud Game Mode on/off argument or assumed to be the DRM helper's enum.
4. The daemon also contains explicit UNIPLAYER integration and ordinary Game Mode coordination. This supports preferring Cloud Game Mode for the internal Tizen player path over treating it as an HDMI Game Mode toggle.
5. The client library exports `avoc_get_low_input_lag_status(int *status)`, but the daemon implementation shows that this is an AVE game-information state, not a direct readback of the Cloud Game Mode DB setting or a proven hardware low-latency flag. Its raw values and decision conditions are documented in the second-pass analysis below. Log it independently, but do not label it as input-lag enabled/disabled.
6. Neither the client getter nor the daemon's stored Cloud Game Mode setting alone proves that AVE/DRM successfully applied the hardware path or that end-to-end input latency improved. Hardware-level confirmation still requires the daemon's AVE/DRM logs or further tracing, and performance claims require measurement.

Because the provenance of the uploaded `libavoc.so` and `avocd` is unknown, same-device/same-firmware pairing is not established. Their relevant Cloud Game Mode and Low Input Lag proxy/service method names and tuple contracts do align, which is protocol-level evidence but not a substitute for confirming the matching firmware pair.

### Moonlight integration implications

For this exact client library, the dynamic lookup declarations should use:

```c
typedef int (*avoc_set_cloud_game_mode_fn)(int onoff);
typedef int (*avoc_get_cloud_game_mode_fn)(int *onoff);
typedef int (*avoc_get_low_input_lag_status_fn)(int *status);
```

Recommended integration and diagnostics:

- Resolve both Cloud Game Mode symbols independently; do not assume one is present merely because the other is.
- On stream start, request Cloud Game Mode only after the internal player connection has started successfully, following the existing post-`LiStartConnectionEx` integration point.
- Query Cloud Game Mode and log the native return code separately from the output state.
- Query Low Input Lag status separately and log its return code and output value separately. Until its enum is decoded, log the numeric value without assigning labels such as enabled/disabled.
- On teardown, request Cloud Game Mode off after releasing the video player, then query the state if the AVOC connection remains usable.
- Update the WMP supervisor/watchdog cleanup path to disable Cloud Game Mode as well, so a worker crash does not leave the setting enabled.
- Do not replace the ordinary Game Mode API globally. Use Cloud Game Mode for the internal-player use case and preserve existing behavior for other source types unless separately justified.
- Do not report the setting as confirmed hardware-level ultra-low-latency operation without AVE/DRM confirmation or measured input-latency data.

**Confirmed by this `libavoc.so`:** exported Cloud Game Mode setter/getter; their one-argument C interfaces; exported Low Input Lag status getter and its output-pointer interface; associated generated proxy helpers and change emitters; ordinary Game Mode and Auto Motion Plus symbol availability.

**Still unresolved after the second pass:** device/firmware provenance; native return-code meanings; accepted Cloud Game Mode values; semantic labels for the AVE game-information fields; source-level DRM helper prototype/enum names; the complete Cloud Game Mode event-to-pipeline transition; model-specific Auto Motion Plus outcomes; runtime permission requirements; and measured latency improvement.

## Second-pass control-flow analysis — Cloud Game Mode, Low Input Lag, DRM and Auto Motion Plus

This section records a second pass over the same uploaded `libavoc.so` and `avocd` files. It resolves several questions left open in the first pass and explicitly separates behavior that is visible in the binaries from behavior that still requires external dependencies or runtime evidence.

### `GetLowInputLagStatus` is an AVE game-information state, not a low-latency readback

The daemon's `on_get_low_input_lag_status` handler at `0x000e1888` calls:

```cpp
int avocd_ave_get_game_information();
```

at `0x0008cd30`, then returns that integer through `avoc_service_complete_get_low_input_lag_status`. It does not read Cloud Game Mode DB setting `0x13A`, does not call `avocd_get_low_input_lag_mode`, and does not query `secvideo_drm_set_input_lag_mode`.

The exact return algorithm in `avocd_ave_get_game_information` is:

1. Read the AVE game-information object pointer from the daemon's global state.
2. Return `3` if that pointer is null.
3. Return `3` if the object's validity/active byte at offset `+0x0C` is zero.
4. Otherwise read the two 32-bit fields at offsets `+0x10` and `+0x14`.
5. Return `2` if both fields are zero; return `1` if either field is nonzero.

Thus the three observed values have these **structural**, not user-facing, meanings:

| Raw value | Proven condition |
|---:|---|
| `1` | AVE game-information object is valid and at least one of its two tracked fields is nonzero |
| `2` | AVE game-information object is valid and both tracked fields are zero |
| `3` | AVE game-information object is unavailable or its validity byte is zero |

The daemon also calls `avocd_ave_get_game_information` after picture-information, game-motion-plus, and smooth-motion-control updates, and emits a separate event identifier `0x1A` with that result. This confirms that the value is a broader AVE game-information state used by multiple AVE update paths. The two tracked fields are not identified conclusively by the available binary evidence; do not rename them as input-lag flags.

The client wrapper `avoc_get_low_input_lag_status(int *status)` stores the returned integer through the caller's pointer and returns a separate native C status code. The proxy/D-Bus method returns one integer status value. On connection initialization failure the native wrapper returns `-7`; callers must treat the output as unknown on any failed native call.

**Correction to the first-pass interpretation:** this getter is useful as a separate AVE-state diagnostic, but it is not confirmation that Cloud Game Mode is enabled, that DRM accepted the low-latency request, or that hardware input latency has been reduced. Values `1/2/3` must be logged numerically until the AVE object fields and their enum contract are identified from the corresponding AVE implementation/header or runtime instrumentation.

### The source-aware Low Input Lag mode is a different mechanism

The daemon has two distinct low-latency-related mechanisms that must not be conflated:

- `avocd_get_low_input_lag_mode(data, source, game_mode)` / `avocd_set_low_input_lag_mode(data, source, value)`: source-aware Game Mode preference/application logic.
- `avocd_secvideo_set_cloud_game_inputlag_mode(enum)` plus `avocd_ave_set_cloud_game_info(onoff, mode)`: Cloud Game Mode AVE/DRM pipeline operations.

The source-aware getter first checks system capability using system-info key `0x3E9`. If unsupported, it logs `low input lag mode isn't supported.` and returns false. For sources whose masked source ID is `0x80000` (the UNIPLAYER family), it compares the requested source with the currently active source; if they differ it returns false, otherwise it returns whether the requested Game Mode equals `1`. Other sources follow the per-source setting/boundary-check path.

The source-aware setter performs the corresponding capability/source checks. For the UNIPLAYER branch, it applies the boolean through `avocd_ave_api_set_low_support_modeb`; the non-UNIPLAYER path uses the source-aware setting machinery. This is the path called from `avocd_set_game_mode` when Game Mode transitions are applied. It is not the Cloud Game Mode DB setting `0x13A` and is not the DRM helper enum described next.

### DRM input-lag enum translation

The daemon imports `secvideo_drm_set_input_lag_mode` from `libsec-video-drm-helper.so.0`. The wrapper `avocd_secvideo_set_cloud_game_inputlag_mode(avoc_cloud_game_inputlag_e)` at `0x0009A9F4` translates its enum before calling that import.

The control flow establishes the following translation:

| Wrapper enum input | First DRM argument | Second DRM argument |
|---:|---:|---|
| `3` | `2` | Pointer to a local integer containing `0` |
| `4` | `2` | Pointer to a local integer containing `1` |
| Any other value | `1` only when input is `2`, otherwise `0` | Pointer to a fixed static option object |

The wrapper checks the imported function's return value: a negative result follows the failure log path; a nonnegative result follows the success log path. The exact C prototype and semantic labels for the imported helper's two arguments are not present in either supplied file. The second argument is passed as a pointer (sometimes to a local integer, otherwise to static option data), but its precise pointee type and the meaning of the first-argument value `2` cannot be safely named without the matching `libsec-video-drm-helper.so.0` or its header.

Do not confuse this enum with:
- Cloud Game Mode on/off (the integer stored in DB setting `0x13A`).
- The AVE `mode` selector described below.
- The boolean source-aware Low Input Lag mode.

### AVE Cloud Game Information operation and call-site behavior

The daemon's `avocd_ave_set_cloud_game_info(int, int)` calls the imported `ave_api_set_cloud_game_info`. Its debug format string names the arguments `cloud_game_onoff` and `mode`, and explicitly documents the second argument:
- `mode == 0`: input-lag mode
- `mode == 1`: picture-quality mode

The helper is separate from the DRM helper. Both paths are involved in the daemon's special-mode handling, but their integer domains must not be merged.

Relevant call sites traced in this binary:

- `on_video_start` at `0x0007AC44` resets the DRM enum to `0`, calls `avocd_ave_set_cloud_game_info(0, 0)`, and calls `avocd_ave_api_set_low_support_modeb(0)`. This is an explicit reset/disable sequence on that video-start path.
- `_avocd_set_special_mode` reads a `avoc_cloud_game_inputlag_e` value from the resolution/special-mode data structure (field offset `+0x1C`) and passes it to the DRM wrapper. In the branch where that enum is not `4`, it calls `avocd_ave_set_cloud_game_info(1, 0)` and disables low-support mode. In the enum-`4` branch it calls the AVE helper with the same runtime value in both arguments and passes that value to the low-support-mode helper.
- Other reset/transition paths, including factory/shop/multiview-related code, call the DRM wrapper with `0`, call `avocd_ave_set_cloud_game_info(0, 0)`, and disable low-support mode.

This proves that the daemon has explicit, coordinated AVE and DRM operations and that the special-mode path chooses between AVE input-lag and picture-quality modes. It does **not** prove that the D-Bus `SetCloudGameMode` handler directly executes one of these call sequences: that handler only stores DB setting `0x13A`, emits event `0x1B`, and completes the D-Bus call. The daemon exports the `CloudGameModeChanged` signal, but the supplied disassembly does not establish the full event-to-pipeline transition or prove that a successful D-Bus setter necessarily reaches the AVE/DRM calls.

### Cloud Game Mode and ordinary Game Mode on UNIPLAYER

The `on_get_game_mode` handler contains a source-aware UNIPLAYER path. After retrieving the per-source Game Mode value, if that value equals `2`, the daemon logs the message that Cloud Game Mode is enabled and changes the ordinary Game Mode result to `AVOC_GAME_MODE_ON_PIPELINE`. This is the concrete code path behind the first-pass string evidence; it is stronger than a string-only inference.

The relevant per-source value is obtained through `avocd_get_game_mode_by_source`, which reads setting `0x103` for the specified source. The handler's branch is conditional on the source-specific value being `2`; the code does not establish that every source or every Cloud Game Mode state follows this path. This explains why ordinary HDMI Game Mode and internal-player/UNIPLAYER Game Mode must not be treated as interchangeable.

The separate `avocd_check_game_mode` path also contains a branch that logs `Cloud Game mode, force set disable` and returns the disabled result under its own condition. Do not interpret that message as proof that the D-Bus setter itself directly disables the hardware pipeline.

### Auto Motion Plus relationship — what is and is not proven

The daemon's Auto Motion Plus policy is conditional and model/state dependent:

- `avocd_is_motion_plus_forced(data)` calls `avocd_get_game_mode(data, &game_mode, 1)` and includes that result in its force-policy evaluation. It also examines photo mode, volatile settings, model configuration, and other state. Its diagnostic format explicitly reports `pc_mode`, `game_mode`, `mirroring`, and `check_motion_plus`.
- Auto Motion Plus check/update paths call this force-policy helper. When forced, the daemon logs that Auto Motion Plus and LED Clear Motion are being forced off.
- `_AVOC_reset_auto_motion_plus(data)` restores saved settings from several DB entries and then calls `_AVOC_update_auto_motion_plus(data, 0, 1)`. It is a restore/reset operation, not a direct Cloud Game Mode setter.
- `_avocd_set_pmode_auto_motion_plus` calls `_AVOC_reset_auto_motion_plus` when the product's motion-plus feature path is active and the requested setting value is `2`; otherwise it gets and reapplies the Auto Motion Plus setting. This is part of picture-mode application.

Because the UNIPLAYER Game Mode getter can report `AVOC_GAME_MODE_ON_PIPELINE`, its result can feed the Auto Motion Plus force-policy evaluation. That is a real indirect relationship. However, the supplied control flow does **not** establish that enabling Cloud Game Mode unconditionally disables Auto Motion Plus on every model. The force decision depends on the other conditions above, and the exact product-specific branch outcomes remain conditional.

The client `libavoc.so` exports native getter/setter/check functions for Auto Motion Plus and a generated proxy helper for `ResetAutoMotionPlus`, but no native exported `avoc_reset_auto_motion_plus` wrapper was found. Do not declare or `dlsym` a native reset symbol that is absent from this library. A caller needing to change Auto Motion Plus through the public native API must use the verified getter/setter contract for the exact library, or deliberately use a separately verified proxy interface.

### Firmware pairing and remaining external dependencies

The two uploaded binaries expose matching Cloud Game Mode and Low Input Lag method names and compatible generated proxy/service operations. That establishes protocol-level alignment for the examined methods. Their different Build IDs are expected for different ELF artifacts and do not by themselves prove either compatibility or incompatibility.

The uploads still lack TV model, firmware/build identifier, extraction date, and extraction method. Therefore the exact same-device/same-firmware pairing cannot be proven from these two files alone. Before deployment, capture both files from the same TV image and record the firmware/build metadata.

The remaining items cannot be conclusively resolved from these two files alone:

1. **DRM helper ABI/enum semantics:** requires the matching `libsec-video-drm-helper.so.0` or its header. The daemon proves the call shape and value translation above, but not the imported function's source-level type names or semantic enum labels.
2. **AVE game-information field names:** requires the matching AVE library/header or instrumentation of the AVE state object. The daemon proves the tri-state algorithm but not the semantic names of the two tracked fields.
3. **Cloud Game Mode event-to-hardware path:** requires tracing the relevant event consumer/runtime callback path on the matching firmware. The D-Bus handler itself only stores and emits.
4. **Physical application and latency:** requires daemon/AVE/DRM runtime logs and an input-to-display latency measurement. Neither a stored setting nor the AVE status integer is a latency measurement.

**Practical diagnostic contract for Moonlight:** log the return code and output value separately for `avoc_get_cloud_game_mode` and `avoc_get_low_input_lag_status`. Treat the first as AVOC's stored Cloud Game Mode setting and the second as the raw AVE game-information state (`1/2/3` per the structural conditions above). Neither alone is proof of successful DRM application or measured ultra-low-latency performance.