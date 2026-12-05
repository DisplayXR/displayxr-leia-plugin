# Android stereo camera source

The Android arm fills the runtime's stereo-camera slots (runtime ADR-043,
`XR_DXR_stereo_camera`) from the tablet's own stereo camera pair. The runtime
stays vendor-neutral. It rectifies, converts, transports, applies consent and
fans frames out. Everything Leia- or OEM-specific lives here:

- the logical camera ids,
- the factory calibration block,
- the hand-over of head tracking.

Code:

- `src/drv_leia_android/leia_stereo_camera_android.{h,cpp}`: NDK Camera2 source and the six slots.
- `src/drv_leia_android/leia_stereo_camera_android_calib.{h,c}`: factory-block parse and stream conversion. Pure C, host-tested by `tests/test_stereo_camera_android_calib.c` (Linux CI).
- `leia_cnsdk_ext_tracking_*` in `leia_cnsdk.cpp`: in-app tracking hand-over.

Design and the measurements behind it: runtime
`docs/roadmap/stereo-camera-android.md` (§11 A0 results, §12 plan).

## Cameras

| Index | Camera | Flags | Frames |
|---|---|---|---|
| 0 | front pair ("3D Camera") | `USER_FACING`, `SHARED_WITH_EYE_TRACKING`, `CALIBRATED` when the block parses | 2 × 1280×720, SBS NV12 (2560×720) |
| 1 | rear pair ("3D Camera, rear") | `CALIBRATED` when the block parses | same |

**Discovery.** The pairs are Camera2 *logical* multi-cameras that are hidden
from the camera id list. The source probes ids 0–15 and keeps the first logical
camera with two physical lenses per facing:

- Lume Pad 2 / nubia Pad 3D II: front = 5 (lenses 1, 3), rear = 4 (lenses 0, 2).
- Phone-class panels expose a different id; the scan finds it.

No id is hard-coded.

**Streams.** The source configures one `YUV_420_888` output per physical lens
at the sensor's 4:3 aspect, 1280×960 for a 1280×720 eye, and nothing else:

- **Eyes:** each eye is the centre 1280×720 crop of its lens's image.
- **Tracking frame:** the main lens's image, 2×2-box-decimated to 640×480. That
  is the whole sensor field of view, which is what the vendor tracking service
  feeds its own detector, at the same intrinsics.

This configuration is forced by two measured constraints:

- **No CPU-readable PRIVATE reader.** The NDK refuses one:
  `AImageReader_newWithUsage(PRIVATE, CPU_READ_OFTEN)` returns
  `AMEDIA_ERROR_INVALID_PARAMETER`. So a CPU NV12 path needs YUV eyes.
- **No second YUV output on a lens.** It aborts the camera HAL; the A0 probe
  measured this with 1280×720 + 640×480.

The vendor camera app's configuration (GPU preview eyes plus a 640×480 YUV
tracking stream) suits the GPU / AHardwareBuffer path (runtime phase A4), not
this one.

**Timestamps.** The sensor clock is `CLOCK_BOOTTIME` (timestamp source
`REALTIME`). Published frames carry the start-of-exposure time converted to
`CLOCK_MONOTONIC` per frame (`time_is_exposure = true`). CNSDK gets BOOTTIME,
which is the clock its "system" timestamps use.

## Factory calibration block

The OEM publishes the stereo calibration as a vendor characteristics key. It
sits on the logical camera and on the **main** lens only: `…eeprom3d_front`
for the front pair, `…eeprom3d_rear` for the rear. The prefix is overridable
with `debug.dxr.leia.scam_calib_key_prefix`.

Vendor keys are not listed by `CameraCharacteristics.getKeys()`. The source
therefore builds the key by name over JNI, the same way an app would.

**When the block can be read (#505).** An empty read is not proof that the
block is absent. A read is final only when the host JavaVM / Context exists
(`leia_cnsdk_get_jni`), the process holds `android.permission.CAMERA`, and
`getKeys()` listed the characteristics of the logical id and both lenses.
Without the permission, the camera service strips the permission-gated vendor
keys from the characteristics. The keys then list without the block although
the HAL publishes it. This was measured on a nubia Pad 3D II: a fresh runtime
install drops the CAMERA grant, and the runtime asks for it again only at the
first stream's consent. Until a read is final, the pair stays **unlisted**:

- no permission: re-checked on every enumerate, with no bound;
- no JNI context: retried for up to 30 s;
- a characteristics call that threw: retried for at most 3 reads.

Each reason logs one WARN (`factory block read deferred: ...`). The pair is
then described once and appears as a NEW camera. The runtime keeps a camera's
first description until the service restarts, and `device_identity` carries
the block's hash, so a camera is never listed raw and upgraded later. The
runtime then fetches the calibration and sends
`XrEventDataStereoCamerasChangedDXR`, and the browser lists "3D Camera".
While any pair is pending, none is listed, so indices stay stable.

**Calibration source, in order** (one WARN per pair names the source that
won and why each higher one was skipped, and again whenever it changes):

1. **The served display config record**: the `stereoCalibrations` entry of
   the pair in the display config the display-config service
   (`com.leialoft.display.config`, `/sdcard/displayConfig.json`) serves,
   read by the plug-in itself, the way the CNSDK core reads it: bind the
   service's `ConfigServiceReadWrite` (action `android.os.IConfigReadWriteInterface`)
   and call `readDisplayConfig`, bounded (1.5 s before the first listing,
   `display config read from the display-config service (...)` WARN), then
   parse the section with CNSDK's `leia_stereo_calibration` contract
   (`leia_scam_served_parse_config`, host-tested). The binding needs a
   `ServiceConnection`, so the .so carries a small dex
   (`src/drv_leia_android/java/.../DisplayConfigBridge.java`, built by javac +
   d8 from the Android SDK at build time, loaded with `InMemoryDexClassLoader`);
   a build without an SDK has no bridge and says so in that WARN. When the
   service cannot be read, the snapshot the first CNSDK core of the process
   took when it read its device config is used instead (CNSDK >= 0.10.91,
   `leia_device_config_get_stereo_calibration` looked up at run time; the
   struct is mirrored with CNSDK's layout asserts; `CNSDK display config
   stereoCalibrations: ...` WARN).
2. **The calibration app's provider** (`content://com.leiainc.calibrationapp.stereo/pairs/<logical id>`,
   column `json`, schema 1, keyed to the block's SHA-256) or its cached
   copy: R only, as before. Only a fallback now: the OEM's auto-launch policy
   blocks a cold start of that provider, so it answers only while the
   calibration app is alive, and a shipped camera cannot depend on it.
3. **The factory block.**
4. Nothing: raw only, an ideal parallel pair downstream.

**Which served entry, and what it replaces.** The entry is matched by
`pair.logicalCameraId` (the last entry of an id wins, as in CNSDK), then by
`pair.lensIds` against the block's main and sub lens: `[main, sub]` as is,
`[sub, main]` with the two lenses swapped and the extrinsics inverted
(R ← Rᵀ, T ← −Rᵀ T), no ids = `[main, sub]` (the writer puts the main lens
first), other ids refused. Tablet front: `["1","3"]`, lens0 = camera 1 =
main, lens1 = camera 3 (the tracking lens) = sub. Phone front: `["1","0"]`,
main = camera 1. R and T keep the record's meaning, `x1 = R·x0 + T` in
each sensor's native (unturned) OpenCV frame, so lens0/lens1 is the block's
main/sub and the SBS left eye is decided afterwards from the geometry,
exactly as for the block.

Two writers fill the section (leia-calibration-suite `StereoConfigSection`),
and CNSDK serves neither `source` nor `method`, so the block SHA-256 tells
them apart:

- **mirror record** (`source: "mirror"`, `factory: null`): both lenses FITTED
  at the pair streams' size (`imageSize`, 1280x960 on the tablet), R and a
  metric T solved jointly with them. It replaces the **whole lens model**
  (intrinsics, distortion, R, T). Taking only its R and T on top of the
  factory intrinsics would mix two solutions: R trades off against the
  principal points in a fit, and T's scale against the focal lengths.
- **user record** (`source: "user"`, keyed to the block's SHA-256):
  R re-estimated against the factory intrinsics. It replaces **R only**, and
  only on the block it was made against (as the provider's record does).

The mirror record's intrinsics go to the active array through the HAL's
array → stream step inverted per axis: the 1280x960 stream is the centred
region of its aspect (the whole 3264x2448 front array; 4160x3120 of a
4208x3120 rear array), `s_x = width / region.w`, `s_y = height / region.h`,
pixel-centre aware like the record (OpenCV): `c_array = x0 + (c + ½)/s − ½`.
The two ratios are equal up to the stated size's rounding; scaling the record
straight to the whole array (4208/1280 vs 3120/960) would stretch it by
1.2 %. From there the usual pipeline brings it to each stream, so at the
1280x960 capture the eyes carry exactly the record's numbers. A mirror record
whose eye order contradicts the HAL's lens poses is refused (never silently
mirrored); one whose R is more than 5° from the block's is refused; without a
factory block a mirror record still calibrates a side-by-side pair.

**When a new calibration is seen.** The pair's calibration is picked before
it is first listed, with the display config read from the service (a read
that times out lists it with what else applies, and the source line says
why: `served display config record skipped (the display-config service could
not be read (no connection within 1500 ms) and no CNSDK core ...)`). The
display config is read again **on every camera open** (off the camera's
thread) and **on every `com.leiainc.calibrationapp.DISPLAY_CONFIG_CHANGED`**
broadcast (extra `what` = `reset` | `overwrite`; the calibration app sends it
after the display-config service's write returns, on every write path: Save,
Repair, Restore, undo). The receiver is registered at run time by the same
dex (`RECEIVER_EXPORTED`, no permission, its own `HandlerThread`); a
calibration app that predates the broadcast is covered by the re-read on
open. `STEREO_CALIBRATION_UPDATED` is deliberately not used: it fires before
the service's cache reset, so a re-read can still get the old config, and it
misses Repair and plain Saves. The choice is also re-made on every
enumerate. Whenever the source
that wins or the numbers the pair publishes change, the pair's **calibration
generation** moves (`calibration generation N -> N+1 (...)` WARN). The runtime
(`XRT_PLUGIN_IFACE_HAS_STEREO_CAMERA_CALIB_GENERATION`, displayxr-runtime
#2803) polls it every 250 ms while the camera streams, re-reads the
calibration, rebuilds its rectifier and moves the frames'
`calibrationGeneration`, which is what a client (DisplayXR Camera) watches. A
runtime without the slot keeps the calibration it read at the first listing
until the service restarts. `debug.dxr.leia.scam_served_calib=0` ignores the
served record.

**Factory block reference size.** A block expressed at an output of the
active array's own aspect (within 1 %; the tablet's 3264x2448 block on its
3280x2464 array) is the whole array scaled, so it is brought to the array per
axis: x by the width ratio, y by the height ratio, pixel-centre aware
(`c' = (c + ½)·s − ½`). A reference of another aspect is a centred crop of
the array and keeps the crop rule.

The rear pair has no entry today: it stays on the factory block, and the log
says so (`served display config record skipped (the served display config has
no stereoCalibrations entry for logical 4)`).

Layout, version 1. Byte 0 is the version. Every value after it is a
little-endian IEEE-754 double:

| Bytes | Content |
|---|---|
| 1–128 | main lens: fx fy cx cy k1 k2 p1 p2 k3 k4 k5 k6 s1–s4, pixels at the reference size (usually the full active array, see below) |
| 129–256 | sub lens, same order |
| 257–328 | R (3×3, row-major) |
| 329–352 | T (mm) |
| 353– | (optional) a precomputed rectification, ignored |

**Convention.** `x_sub = R · x_main + T`, as in OpenCV `stereoCalibrate` with
camera 1 = main.

**Eye order.** In the PUBLISHED frame (after any turn), the lens whose
centre lies at −x of the other, i.e. on the camera's own left, is the SBS left
eye. Which lens that is depends on the module: on the 15 mm front pair of an
Android 12 tablet it is the sub lens (block T = (+15, 0, 0) mm), on the 25 mm
front pair of another tablet model the main lens (served record T =
(−25, 0, 0) mm). The source hands the runtime `R_rl`/`T_rl` in its
`x_right = R_rl · x_left + T_rl` convention.

The block's convention is not the same on every module: a tablet's block is
`x_sub = R · x_main + T`, a phone-class front module's is
`x_main = R · x_sub + T` (its factory tool took the sub lens as stereoCalibrate's
first camera). The block cannot tell the two apart, so the HAL's own lens
poses may decide (`ACAMERA_LENS_POSE_TRANSLATION`: the lens's optical centre
in the Android sensor coordinate axes, x right as the user sees the screen in
the natural orientation, y up, z out of the screen; with reference
`PRIMARY_CAMERA` relative to the largest lens of that facing, which sits at the
origin). Only sub − main is used, so it does not matter which lens is the
origin, and `LENS_POSE_ROTATION` is not needed (it orients the lens, the
translation is already in device axes). The offset goes to the upright camera
image (x mirrored for a front lens, which faces the user; y flipped because
image y points down), then by (turn − sensor orientation) clockwise into the
published frame (`leia_scam_pose_sub_side`). The published x axis decides.

**The poses decide only when they measure this pair**: |sub − main| must be
within 15 % of the calibrated baseline (|T| of the block or record being
oriented, `LEIA_SCAM_POSE_BASELINE_TOL`), the offset must be within 45° of the
published x axis, and both lenses must share one comparable reference (not
UNDEFINED / AUTOMOTIVE). When they decide and put the sub lens on the other
side from the block, the block is re-read in the other convention (R ← Rᵀ,
T ← −Rᵀ T, `leia_scam_factory_orient_by_pose`) before anything is derived from
it. Otherwise the block decides alone.

Every known device, with the values its HAL published (rows marked * are the
ones where the poses decide):

| Device, pair | Sensor orient., turn | HAL poses (mm) | Calibrated baseline | sub − main, published frame | Poses say | Block / record says | Measured correct |
|---|---|---|---|---|---|---|---|
| Android 12 tablet, front (lenses 1 + 3) | 270, 0 | main 1 (1.1, −10.0, 0), sub 3 (0, 0, 0) | 15.03 mm (pose 10.1 mm = 67 %) | (+10.0, +1.1): sub at +x | left = main (ignored: wrong length) | left = sub | **left = sub** |
| same tablet, rear (lenses 0 + 2) | 90, 0 | "same pattern" (one lens ~10 mm off the other) | 30.03 mm | — | ignored: wrong length | its own order | agrees with the block |
| portrait-natural phone, front (lenses 1 + 0) * | 270, 270 | main 1 (0, 0, 0), sub 0 (−15.3, −0.75, 0) | 14.90 mm (pose 15.3 mm = 103 %) | (+15.3, +0.75): sub at +x | left = main | left = sub (other convention) | **left = main** |
| second tablet model, front (lenses 1 + 3) | 270, 0 | main 1 (−15.3, −0.75, 0), sub 3 (0, 0, 0) | 24.70 mm (served mirror record; pose 15.3 mm = 62 %) | (+0.75, −15.3): along y | nothing | left = main | **left = main** |
| second tablet model, rear (lenses 0 + 2) | 90, 0 | main 0 (−15.3, −0.75, 0), sub 2 (0, 0, 0) | 45.15 mm (pose 15.3 mm = 34 %) | (−0.75, −15.3): along y | nothing | left = sub | **left = sub** |

The Android 12 tablet's front poses are 10.1 mm for a 15.03 mm pair and, read
as the Android definition says, put the main lens on the camera's own left;
the field measured the opposite (`debug.dxr.leia.scam_swap=1`, left = sub, is
the right depth). The second tablet model publishes the phone's exact numbers
(−15.3, −0.75, 0) mm on its lenses 0 and 1, for 25 mm and 45 mm pairs, and the
same `LENS_POSE_ROTATION` (a half turn about y) on front and rear lenses alike:
these HALs fill the pose keys with template values, which only the phone's
module happens to match. No single reading of the definition (negating the poses,
reversing the turn, dropping the front mirror) makes both that tablet and the
phone right: each one breaks the phone, whose poses are the right length and
were measured right. A length check does, and states why: those poses are not
a measurement of this pair. What the data cannot separate from it is "trust
the poses only when the main lens is the pose origin" (the tablet's origin is
its sub lens, the phone's its main lens), which has no basis in the Android
definition. On a new device, read `dumpsys media.camera` (`lens.poseTranslation`,
`lens.poseRotation`, `lens.poseReference`, `sensor.orientation` of both
physical lenses), the plug-in's `pair eye order from the HAL's lens poses` line,
and check the depth with both `debug.dxr.leia.scam_swap` values.

The scan log prints the inputs and the verdict once per pair (`front pair eye
order from the HAL's lens poses (reference PRIMARY_CAMERA): main 1 at (...) mm,
sub 3 at (...) mm; sub - main in the published frame (front: x mirrored, y
down, then turned 90 deg cw = turn 0 - sensor orientation 270) = (+10.0, +1.1)
mm, axis x, |sub - main| 10.1 mm = 67 % of the calibrated baseline 15.0 mm
(must be 85..115 %) -> poses put sub at (no decision), the block at - x; they
decide NOTHING: ...`), then the EFFECTIVE order and what decided it (`SBS left
= sub lens 3 (factory block; HAL lens poses ignored, their length is not the
calibrated baseline)`). `debug.dxr.leia.scam_swap=0|1` still forces the order;
`debug.dxr.leia.scam_pose=0` ignores the poses.

**Main lens.** On the tablets the main lens is the one the vendor tracking
service tracks from: its intrinsics match the service's logged 640×480 values
(fx 338.6, fy 345.6).

**Tracking lens.** CNSDK tracks from the display config's `trackingCameras[0]`
(or `debug.cnsdk.cam`). Its C API before 0.10.89 only indexes `cameras[]`,
whose order is not the tracker's (phone-class: `cameras[0]` = "0",
`trackingCameras[0]` = "1"). So the in-app tracking lens, and the cores' camera
offset for the frame-listener face fallback, are: CNSDK's
`leia_device_config_get_tracking_camera_data` when the loader has it (looked up
at run time, CNSDK PR #763); else the `cameras[]` entry of the factory main lens
(WARN); else `cameras[0]` (WARN), with the in-app feed then on the factory main
lens. `debug.dxr.leia.scam_track_lens=<id>` forces the feed.

**In-app tracking intrinsics.** The vendor tracking service is calibrated on
its OWN capture of the tracking camera (the config's `calibResolution`, e.g.
640×480 at 90 fps), and that capture can be a narrower cut of the sensor than
ours: on the phone-class front lens the 90 fps mode is 2288×1284 (2×2-binned
4576×2568), so its 4:3 640×480 spans 3424 sensor columns, while our 1280×960 at
30 fps spans 4192 (mode 4192×3144). Our 640×480 then sees a field 1.224× wider.
So each core feeds its in-app tracker the tracking camera's CONFIGURED
intrinsics re-expressed for our frame (`leia_scam_track_intrinsics_from_config`:
f / ratio, principal point scaled about the centre; phone: fx 350 → 285.9),
whenever the core knows that camera's intrinsics and it is the lens we feed.
Otherwise it falls back to the factory block's values, with a WARN. The ratio
(`leia_scam_track_fov_ratio`) comes from the HAL's sensor-mode table
(`org.quic.camera2.sensormode.info.SensorModeTable`): each stream is served by
the largest mode that runs at its rate, at the largest integer bin that fits
the array, and the stream is the largest centred cut of its aspect. With no
table the ratio is 1, because Camera2 promises every stream the same field.
`debug.dxr.leia.scam_track_fps` (default 90) is the tracker's rate, and
`debug.dxr.leia.scam_track_fov_ratio` overrides the ratio. Each choice is
logged as one WARN.

**Stream conversion.** A 16:9 stream from the 4:3 array is the array scaled to
the stream width, with the rows centre-cropped:
`cy' = (cy − H/2)·s + h/2`.

**Reference size.** The block is usually expressed at the full active array.
Some modules use a listed output size instead. The phone-class front module's
block centres on its largest 4:3 output, **4192×3144**: the principal points
(2098.2, 1565.6) / (2094.8, 1568.1) sit 2–6 px from that size's centre. They
are 190 px off the 4576×3168 array's centre, and about 6 px off a centred
4208×3120. Rule (`leia_scam_pick_calib_reference`): keep the array unless both
principal points are more than 3 % off its centre and a listed YUV / JPEG
output size has them within 1 %. The closest such size wins. The block is
then re-expressed at the array through the HAL's own array → stream step
(largest centred region of the stream's aspect, scaled). For the phone that
puts the principal point at (2290, 1578), close to the array centre (2288,
1584). The tablets' blocks sit within 0.6 % of their array centre, so nothing
changes for them.

**Vertical pairs (phone held upright).** When `|T.y| > |T.x|`, the two lenses
are stacked along the sensor's y axis (phone-class front: T = (0.37, 14.89,
−0.48) mm). The runtime's rectifier only takes side-by-side pairs. The source
therefore turns each eye clockwise by the sensor orientation (270 on the
phone). It publishes 720×1280 portrait eyes, upright in the device's natural
orientation. The calibration turns with them, as the **last** step after any
calibration source (a later recalibrated R included):
`fx' = fy`, `cx' = H−1−cy`, `cy' = cx` per 90° step, `p1' = p2`, `p2' = −p1`,
`R' = Q R Qᵀ`, `T' = Q T` with `Q = [[0,−1,0],[1,0,0],[0,0,1]]`. The eye
order is then decided on the turned geometry. The 640×480 tracking frame is
cut from the unturned capture, so the in-app tracker's intrinsics do not
change.

**Frame orientation (runtime `XR_DXR_stereo_camera` v7).** Each camera
reports how its published frame is turned, so a consumer (the DisplayXR
Browser) does not stack its own turn on top of ours:
`info.frame_orientation` = the clockwise turn that makes the published frame
upright in the device's natural orientation (Camera2 `SENSOR_ORIENTATION`
semantics), i.e. `(sensor orientation − turn) mod 360`
(`leia_scam_frame_orientation_deg`). Portrait-natural tablets publish unturned
frames and report their sensors' **270** (front) and **90** (rear), exactly the
Android CDD fallback the browser used before; the phone-class front pair, turned
by its sensor's 270, reports **0**. Without `ACAMERA_SENSOR_ORIENTATION` the
value is left UNKNOWN. Compiled only against runtime headers that define
`XRT_PLUGIN_STEREO_CAMERA_INFO_HAS_FRAME_ORIENTATION`; built against older ones
the field is absent and the runtime reports UNKNOWN.

Measured on a Lume Pad 2:

| Pair | Baseline | f at 1280×720 | Rotation between lenses |
|---|---|---|---|
| Front | 14.99 mm | ≈ 676 / 690 px | ≈ 0.46° (mostly roll) |
| Rear | 30.03 mm | — | ≈ 0.3° |

## Head tracking while the front pair is open

Opening the front pair takes the tracking service's camera away, because both
use the same lens. While a front stream is open, every CNSDK core in this
process tracks **in-app**. `leia_cnsdk_ext_tracking_begin` performs the switch
on each core:

1. Stop and disable face tracking.
2. Attach a fresh shared-camera sink.
3. Set the in-app runtime.
4. Re-enable and restart tracking, re-attach the frame listener, and re-apply
   the eye-tracking mode.

The weave is gated (`tracking_cycling`) for those few milliseconds. A core
created while a stream is open joins in-app when its worker first starts
tracking. On close, `leia_cnsdk_ext_tracking_end` switches every core back to
in-service.

**Feeding.** A feeder thread pushes each 640×480 Y8 frame through the C API:

1. `leia_shared_camera_sink_on_intrinsics_change` with the tracking lens's
   intrinsics at 640×480, mirrored. It runs first, then every 60 frames.
2. `leia_shared_camera_sink_on_image` with a tight 640 stride, rotation 0, and
   a BOOTTIME timestamp.

Detection runs on the caller's thread, so frames are latest-wins and never
queued, and the capture callback only overwrites the slot. The tracking frame is
cut from every tracking-lens image *before* pairing. CNSDK resets its predictor
on a gap above 70 ms, so a lost pair must not become a lost tracking frame.

**The engine's idle throttle sleeps the feeder.** CNSDK's `FrameThrottle`
(`Engine::ProcessFrame`, 0.10.95) turns on 5 s after tracking starts once no face
was seen for 2 s. From then on every frame that arrives within 500 ms of the last
processed one is skipped *and the caller sleeps until 500 ms have passed*, under
the engine's frame lock. With its own camera the caller is CNSDK's camera
thread; with a shared-camera sink it is our feeder. The sink then gets about 4
frames/s in pairs (one processed, one skipped and slept on), whatever the camera
delivers. Nothing upstream of the feeder slows down: pairs, the 3D stream and
the capture callback keep the camera rate. The fix for the sleep belongs in
CNSDK (a shared-camera sink should be skipped without sleeping, or not throttled).

**Which lens.** The engine applies its configured tracking camera's pose and
intrinsics, so the fed frames must come from that lens (on a nubia Pad 3D II
it is the pair's sub lens, `"3"`). A stream can open before this process's
core has read its device config; the lens is then guessed (the factory main
lens), and the feeder asks again every second and switches to the configured
lens, re-pushing intrinsics, as soon as a core knows it
(`tracking lens 1 -> 3 once the cores knew their tracking camera`).

**Rate WARN.** Every 10 s while the pair is owned:

```
tracking feed 30.0 captured/s -> 3.9 fed/s to the sink (call avg 254.0 ms max 501 ms, longest gap 501 ms,
20 engine stall(s) >= 400 ms), faces 0.0/s of 118.6 polls/s, lens 3
```

`fed/s` far below `captured/s` with stalls is the throttle; `faces/s` counts face
polls (`leia_cnsdk_get_primary_face`) that got a face from the core.

**Frame dump.** `adb shell touch /sdcard/Android/data/<runtime-pkg>/files/dxr_track_dump_trigger`
writes the next fed frame, exactly as the sink got it, to `dxr_track_frame.pgm`
in the same directory (Y8, 640×480, sensor-native: the engine rotates it).

**CNSDK #762.** The Java/JNI `SharedCameraSink.onImage` bugs it fixes (padded
Y stride, non-zero rotation) are not on this path. Nothing here changes when
the pin moves to CNSDK ≥ 0.10.88.

## Capture modes, controls and stills (runtime `XR_DXR_stereo_camera` v8)

The eight v8 slots (runtime PR #2803, spec §5.5–§5.7 and §9b) are compiled
only against runtime headers that define `XRT_PLUGIN_IFACE_HAS_STEREO_CAMERA_MODES`,
`_CONTROLS` and `_STILL`. Built against older headers (the pinned Android tag),
the source behaves as before: one mode, no controls, the template's focus.
The pure-C half (mode list, metering mapping, control plan, capture result)
is `leia_stereo_camera_android_modes.{h,c}`, host-tested by
`tests/test_stereo_camera_android_modes.c`.

The numbers below come from the stage 0 measurements on an NP02J rear pair
(DisplayXR Camera, `docs/STAGE0.md`): 29.80 fps in every mode that keeps up
(never 30.0), YUV at full rate up to 3264x2448 per lens, 4000x3000 and
4208x3120 YUV at ~27.4 fps with ~220 ms latency. Those are the full-array
sensor mode's numbers; the rear stream now runs the binned mode where it can
(*Rear pair: the binned sensor mode* below).

### Rear pair: the binned sensor mode

The rear sensors list four modes in the HAL's sensor mode table
(`org.quic.camera2.sensormode.info.SensorModeTable`): 4208x3120 at 30 fps (the
full array), 2104x1560 at 59 (the whole array binned 2x2: the same field of
view), and two 1280x720 high-speed modes (another field). The HAL picks the
mode from the **requested rate**, not from the stream sizes. Measured on the
tablet, per lens, from the capture results:

| Request (`AE_TARGET_FPS_RANGE`, a session parameter) | Sensor mode | Read-out (rolling-shutter skew) | Frame | Image arrives after its stamp |
|---|---|---|---|---|
| 30, any stream sizes, with or without the JPEG outputs | full array | 32.5 ms | 33.3 ms | 65-130 ms |
| 36 .. 58 | binned 2104x1560 | 16.4 ms | 1/n (frame duration stretched) | |
| **45** (the default) | binned 2104x1560 | 16.4 ms | 22.2 ms (45.0 fps, steady) | |
| 59 (the listed rate) | binned 2104x1560 | 16.4 ms | 16.95 ms (59.0 fps alone; ~49 beside the head tracker) | 44-72 ms |
| 60 | a high-speed mode | 5.3 ms | 23.8 ms (42 fps, irregular) | not usable |

`SCALER_CROP_REGION` is the whole array in all of them. A rate above the
binned mode's listed one (60) selects a high-speed mode; any rate from 36 up to
the listed 59 keeps the binned mode and stretches its frame. So the rear stream
asks for **45 fps** (`LEIA_SCAM_REAR_DEFAULT_FPS`, or the binned mode's own
rate if that is lower) whenever that mode is at least the capture size on both
lenses (`leia_scam_pick_fast_rate`: the array's aspect exactly, not smaller
than the capture, faster than the full array). Both stream captures qualify
(1280x960 and 1920x1440); a larger one (`debug.dxr.leia.scam_max_stream`) stays
on the full array at 30.

**Why 45 and not the listed 59: the head tracker shares the sensors' budget.**
On the tablet (Android 13) the head tracking service streams its own lens at
90 fps while the rear pair runs, and the three sensors together sustain about
180 frames/s. Measured with a simulated viewer, DXR Camera at 1920x1440 per
lens, 26 s windows:

| Rear asked at | Rear delivered | Tracker lens | HAL frame drops (per 5 s, settled) | App renders |
|---|---|---|---|---|
| 30 (full array) | 29.8 | 88-89 | 0 | 54-56 |
| **45** | **45.0** | **87-90** | **0** | **52-58** |
| 48 | 47.3 | 87 | 4-16 | 51-54 |
| 50 | 47-49 | 79-87 | 4-216 | 36-50 |
| 59 | ~49 | ~73 | 150-270 | 35-37 |

Every drop is the tracker lens's (its start-of-frame gaps are multiples of
11.1 ms). With the tracker held at 30 fps the rear pair does deliver 59.0, so
`debug.dxr.leia.scam_rear_fps=59` remains useful where nothing else streams. Through the runtime, a consumer that asks for 30 fps still
gets 30 (the service drops every other frame); each frame is about 70 ms
younger than before (camera app, 1920x1440: 71 ms from capture to acquire
against 143 ms; a rectified 1280x720 stream: 90 ms against 159 ms).

What it costs:

- **Exposure is at most one frame**, 22.1 ms at 45 fps (16.9 ms at 59)
  instead of 33.3 ms: in low light the stream is noisier (higher gain) than
  it was.
- **A JPEG still must be asked at the full array's rate.** The binned session
  accepts the 4096x3072 JPEG outputs, but a still request at the stream's
  rate (measured at 59) returns a
  JPEG of that size read out in 16.4 ms: the binned image scaled up. The still
  request therefore carries the full array's rate (30): the HAL reads that
  one request out from the full array (32.5 ms) and returns to the binned
  mode by itself. The stream pauses about 0.4 s for it, and both JPEGs arrive
  550-600 ms after the request instead of 290-320 ms (plug-in total 700-750 ms
  against 415-470 ms; measured under the 59 fps stream). The still log names
  the read-out time of the still and of the stream; if a still ever comes back
  with the stream's read-out time, one WARN says its pixels are scaled up.
- **The sensors switch mode twice per JPEG still**, which can move the lens
  phase of the stream (16 of 90 stills in one run). The 30-pair comparison after
  each still (*Pairing*) then measures the phase again and re-pairs
  (`debug.dxr.leia.scam_still_rephase=repair`, the default: no frame held, the
  eyes end within half a frame, 11.1 ms at 45 fps; `restart` also re-rolls a gap over the
  threshold, stopping the stream for each try; `off` only logs).
- **The still's white balance and exposure do not settle in one frame.** The
  HAL's AWB starts over at the switch: on one dim, warm-lit scene a still taken
  that way had R/B 2.77 against 1.78 for a still from a 30 fps stream, and was
  13 % darker; two pre-roll frames at the still's rate gave 2.18, four 2.13.
  The still request therefore carries the stream's converged colour gains and
  transform with AWB off for that one request
  (`debug.dxr.leia.scam_still_wb=stream`, the default; `auto` leaves it to the
  HAL): R/B 2.25, the viewfinder's balance. It is still warmer than a 30 fps
  still and about 8 % darker (ISO 1200 against 1250-1350 at the same 33 ms):
  the binned stream itself balances warmer than the full-array one, and its
  exposure is clamped. `debug.dxr.leia.scam_still_preroll=<n>` (default 0)
  sends n stream-output requests at the still's rate ahead of the JPEG
  request; it costs about 15 ms a frame and changed neither the eye gap nor
  the exposure enough to be the default.
- **Never `TEMPLATE_STILL_CAPTURE` in this session**: in the binned mode (seen
  at 59 fps) it starts a
  multi-frame pipeline that never finishes and takes the camera service down
  for every client until the HAL process is restarted (seen once, from a
  probe; the plug-in uses `TEMPLATE_PREVIEW`).

### A JPEG still's two eyes: checked, and taken again

A JPEG still takes both eyes from **one** request, so no re-pairing can fix
it. Its two lenses' physical start-of-exposure stamps are read from its own
capture result before it is reported ready:

- within the lens-phase threshold (3 ms, `debug.dxr.leia.scam_phase_max_ms`):
  delivered;
- over it: the capture is restarted (the lens-phase restart: frames held, the
  lock measured again) and the still is taken again, at most
  `debug.dxr.leia.scam_still_retries` times (default 2, 0 = never);
- still over it after the retries: the attempt with the smallest gap is
  delivered, with one WARN (`STILL n DELIVERED WITH ITS EYES' EXPOSURES x ms
  APART`).

The gap is a property of the running capture, not of the one request, which is
why a plain second request is not enough: runs on the tablet saw 47.6 ms on ten
stills in a row under a 30 fps stream (a state the first still put the sensors
in), and -12 to -18 ms on every attempt of four stills in a row under the
59 fps stream while the stream itself was in phase. With the restart, each of
three such stills came back at 0.000 ms on the first retake.

How often, on the tablet: 7 of 135 first attempts under the 59 fps stream were
over the threshold (5 before the restart existed, in two sessions; 2 after,
both 0.000 ms on the retake), and 11 of 34 under a 30 fps stream (10 of them
in the one session described above). A still that needs a retake takes
2.9-4.3 s instead of 0.7 s, and the stream stops for the restart.

The still log line carries every attempt's gap, and the still's capture result
carries both eyes' times whenever they differ.

The fallback rules are the front pair's (`debug.dxr.leia.scam_front_fps`): the
rate drops to 30 for that open only when the camera rejects the session or the
repeating request at the fast rate as such, or when two sessions in a row at it
deliver no image. `debug.dxr.leia.scam_rear_fps=30` keeps the rear pair on the
full array as before.

Not verified by an image yet: that the binned mode's picture covers exactly
the full array's field (the HAL reports the whole array as the crop region and
the mode is listed at exactly half the array). The calibration is derived from
the array, so a different field would show as a scale error of the rectified
pair.

### Modes

Every mode has the default eye's **horizontal** field of view about the same
optical axis, with square pixels; only the vertical extent differs. That is
what lets the runtime derive each mode's calibration from the default's
(§5.5: `s = w / w_default`, `f' = f s`, `cx' = (cx + ½) s − ½`,
`cy' = (cy + ½ − h_default/2) s + h/2 − ½`). For a listed size the HAL serves
the centred region of its aspect; the eye keeps exactly the default's columns
of it (a whole, even number, centred at an even offset) and either every row
or the default's 16:9 cut. 16:9 capture sizes see the whole array width
(4208 columns on the rear pair) while the 4:3 default sees 4160, so they never
become modes of their own.

| Pair | Mode | Capture per lens | Flags | Switching to it |
|---|---|---|---|---|
| both | **1280x720** (default) | 1280x960 YUV | stream, still | — |
| both | 1280x960 | 1280x960 YUV | stream, still | new crop of the running capture: no frame lost |
| rear | 1920x1080 | 1920x1440 YUV | stream | session reconfigure |
| rear | 1920x1440 | 1920x1440 YUV | stream | session reconfigure (free between 1920x1080 and 1920x1440) |
| rear | 4096x3072 | JPEG output, 4096x3072 | still | none: the JPEG outputs are in every rear session |

- **One further stream capture only**: the largest listed YUV size within the
  stream cap (default 1920x1440, `debug.dxr.leia.scam_max_stream`) whose
  listed minimum frame duration is at most 1/30 s. The runtime serves any size
  in between by downscaling, so more captures would only add reconfigures.
- **Reconfigure** (rear, `set_mode` to the other capture): the device stays
  open, the new session replaces the old one (stage 0: 86–124 ms to
  configure, ~85 ms to the first frame at 1920x1440), the sequence keeps
  counting. One WARN per switch gives the time. A failed switch rebuilds the
  previous capture and returns BUSY; if that also fails the watchdog re-opens.
- **Lazy session**: `open` no longer starts the capture; the first `wait_frame`
  or `set_mode` does, so a `set_mode` right after open opens straight into the
  wanted mode.
- `maxFrameRate` is the **measured** rate of the mode's capture (the default
  capture's or the further capture's, once it has run), else 0. The HAL lists
  33.33 ms for every size, including the ones that deliver 27.4 fps, so its
  table is never reported.
- A turned pair (phone held upright) lists the default only: its published
  horizontal is the sensor's vertical.

**The calibration is pixel-centre aware** (changed with v8, also for older
runtimes): the array → stream step is `c' = (c − offset + ½)·s − ½` (pixel
centres at integer coordinates, as the block's OpenCV numbers and the
runtime's rule use) instead of `c' = c·s`. The two differ by `(s − 1)/2`
pixels, about −0.35 px for 1280 of a 4208-column array; with the old rule the
runtime's derivation would put a 4096x3072 still's principal point ~1.1 px off.
The host test checks, for every listed mode on the tablets' numbers, that the
runtime's rule applied to the default calibration equals the calibration
computed for the mode directly from the factory block. The tracker's 640x480
intrinsics keep the old rule (unchanged).

### Front pair (shared with head tracking)

The front pair lists only the default and 1280x960: both are cuts of the same
1280x960 capture, so a mode switch changes nothing for the camera session and
nothing for the **tracking feed** (the 640x480 frame is cut from every
tracking-lens image of that capture, before pairing, whatever the mode). No
larger stream mode (a reconfigure stops the feed for well over CNSDK's 70 ms
predictor window) and no JPEG output (an extra output on the tracking lens
changes its session; not measured). A still on the front pair is the next
stream pair, at 1280x720 or 1280x960: no session change, no tracking gap.

### Controls

`get_control_caps` advertises what the source can apply:

- **Focus.** On a pair whose lens focuses, the source runs the AF state
  machine **OFF** and drives both lenses with one logical
  `LENS_FOCUS_DISTANCE`. Stage 0: one logical distance moves both lenses
  (they agree within ~0.03 D, settled ~260 ms after the request), while
  continuous AF and an AF trigger move lens 0 only, and the HAL lists no
  per-lens request keys. So only **MANUAL** and **LOCKED** are advertised;
  the app focuses from the stereo pair itself. With no focus control set
  (`valid_controls == 0`, or the focus bits clear) the source's default is a
  fixed **0.5 D (2 m)**: the lens's ~0.31 D floor is about its hyperfocal
  distance (~3.2 m), so at 2 m the depth of field spans ~1.2–5.3 m, the range
  people and tabletop scenes are shot at, at the cost of sharpness at
  infinity (0.31 D would cover ~1.6 m–∞). LOCKED, and MANUAL without a
  distance, keep the distance in force. The caps say so:
  `default_focus = FIXED`, `default_focus_distance_diopters = 0.5` (AUTO with
  HAL AF; UNKNOWN on the fixed-focus front pair, whose minimum focus distance
  0 already tells). There is no HAL signal that tells
  whether its AF drives both lenses of a logical pair, so this is the default
  for every pair; `debug.dxr.leia.scam_hal_af=1` opts a device back into the
  HAL's AF (CONTINUOUS_AUTO, AUTO_ONCE with one `AF_TRIGGER_START` per
  `focus_trigger` change, LOCKED = AUTO without a trigger).
- **Metering point**: one `AE_REGIONS` rectangle (and `AF_REGIONS` with HAL
  AF), 5 % of the logical array's shorter side, centred on the point. The
  point arrives normalised in the raw left eye of the delivered frame; it is
  mapped through the turn (if any) and the centred crop into the capture, then
  through the HAL's array → stream step into the lens's active array, and
  proportionally into the logical camera's array (regions are relative to it).
  No mirror: the published frames are sensor images. Mapped once when the
  controls arrive, so a later crop change keeps pointing at the same spot.
- **Exposure compensation**: the HAL's range and step (rounded, clamped).
- **Front pair**: fixed-focus lenses, and metering / compensation would move
  the exposure the tracker sees, so it advertises **no controls** unless
  `debug.dxr.leia.scam_front_controls=1` (metering + compensation).

A cleared bit puts back the request template's own value (or removes the
tag). The state is applied to the repeating request at once and to every
session built later (mode switch, watchdog re-open; with HAL AF and
AUTO_ONCE a re-open searches again).

**Capture result** (`get_capture_result`, only what the HAL reported), from
`ACaptureSessionLogicalCamera` callbacks:

| Field | Source |
|---|---|
| focus distance | the logical result (it commands both lenses). With APPROXIMATE calibration it may be the commanded value, not a sensed one |
| focus state | AF off: the two lenses' `LENS_STATE`, MOVING on either = SEARCHING, both STATIONARY = LOCKED. HAL AF: the logical `AF_STATE`. Fixed focus: FIXED |
| exposure, ISO | the left eye lens's physical result, else the logical one |
| per-eye exposure start | the two physical `SENSOR_TIMESTAMP`s, **only once they have proved independent** |

Per-eye times: stage 0 found this HAL stamps both lenses with one synthesized
time on 99.7 % of frames, although lens 2's buffers arrive 12–16 ms after
lens 0's. Equal stamps are therefore not evidence of sync. The source sets
the per-eye bit only after 60 frames with both stamps of which at least one in
ten differed (`leia_scam_eye_times_tracker`); on the NP02J that never
happens, so the bit stays clear and `captureTime` is the only time.

### Pairing and per-eye times

Two different clocks are in play, and they disagree on this HAL:

- **Image stamps** (`AImage_getTimestamp`, one per lens): what **pairing** uses.
  On the NP02J they are equal for both lenses (stage 0: one synthesized stamp,
  interval std 0.000 ms), although lens 2's buffers arrive 12–16 ms later.
- **Physical result stamps** (`SENSOR_TIMESTAMP` in each lens's physical
  result of an `ACaptureSessionLogicalCamera` callback): what the per-eye
  capture times report, and only once they have proved independent.

A pair is the left image with the right image whose stamp is the closest
within the tolerance (default 8 ms, `debug.dxr.leia.scam_pair_tol_ms`,
always capped at 0.3 of the frame period measured from each lens's own
consecutive stamps), so a constant lens offset of a few ms still pairs and two
different frames (one period, 33.56 ms, apart) never do. Before v8 the rule
was the first image within 1 ms.

**What stamps cannot show.** Because the image stamps are synthesized, a
pair whose lenses delivered DIFFERENT sensor frames under one request would
still carry equal image stamps and pair. The physical stamps are the only
witness. Device runs of this branch saw them at a constant −6.5 ms (R − L)
in one stream (a plausible sensor phase: reported, and harmless to pairing)
and, in another, jump to −39.1 ms (one period + 5.6 ms) right after a
ZSL still and stay there: that would be a one-frame temporal mismatch in
every later pair if the physical stamps are right. The still request
therefore uses `TEMPLATE_PREVIEW` by default; whether ZSL really slips a
lens, and whether the pixels follow the physical stamps, needs the
diagnostics below and an optical check (a moving object or a stopwatch on a
screen in both eyes of one pair).

The still request's results come through their own callbacks and never
stand in for a stream frame's result, nor count towards the per-eye-time
decision. Per-eye times stay withheld until 60 frames had both physical
stamps and at least one in ten differed; the first ~60 frames of a stream
therefore always report no per-eye times, even when the offset is constant.

**Diagnostics** (WARN):

- at each stream start: the pairing tolerance;
- every 10 s: min/median/max of R − L image stamp over the paired frames, of
  R − L physical result stamp, and of image − physical stamp per lens; the
  candidates rejected for exceeding the tolerance; images dropped unpaired
  per lens; whether per-eye times are reported;
- once 30 pairs followed a still: `after still <id>: R-L median image stamp
  a -> b ms, physical result stamp c -> d ms`, flagged `CHANGED` when either
  median moved by more than 1 ms.

Image − physical per lens is the decisive number: equal image stamps beside
a physical skew mean the HAL synthesizes the image stamps.

### Lens phase

**Measured** (dev runtime, rear pair at 1920x1440, the 10 s pairing WARN):
`R-L image stamp 0.000/0.000/0.000 ms; R-L physical result stamp
-40.615/-40.615/-40.615 ms; image-physical L -40.615, R 0.000`. Over four
opens of the tablet's rear pair the R − L gap between the two lenses'
start of exposure was **0, −6.5, −39.1 and −40.6 ms**: fixed within a
session, re-rolled at each open, unchanged by a still. The two sensors
free-run (sync type APPROXIMATE) and the HAL stamps both images with one
time (here the right lens's), so pairing by image stamp pairs the two
buffers of one REQUEST, whatever their real exposure times. The calibration
session measured the same on a phone's front pair (0 ms in about half the
opens, else up to 40 ms; visible as depth error when the device rotates).
It is a real exposure-time offset between the eyes.

The gap is **bimodal** on the tablet's rear pair: exactly 0.000 ms, or about
−35 to −42 ms (once −6.5 ms). An exact 0.000 is either a hardware frame sync
that locked (one shared start of frame) or the HAL reporting one stamp for
both lenses in that state; timestamps cannot tell which. Unless the pair
declares CALIBRATED sensor sync it is now treated as "gap unknown", not as
"in sync" (step 6 below).

Measured with the lock (d3f76be, rear 1920x1440, 7 opens): session restart
−38.965 → 0.000 after 1 (420 ms), 0.000 without one, −36.480 → 0.000 after 1
(417 ms); device restart −38.168 → −42.085 → −40.525 → 0.000 after 3 (236 /
294 / 278 ms), −34.791 → 0.000 after 1 (257 ms), −38.024 → 0.000 after 1
(246 ms). Both levels re-roll the phase. First frame at the client: 706 ms
without a restart, ~1.6–1.7 s with one, 3.3 s with three.

**Lock** (`leia_scam_phase_*`, after every start):

1. Measure the gap G = R − L of the two lenses' physical `SENSOR_TIMESTAMP`
   of one request over the first 12 pairs (median).
2. **Re-pair to the nearest frame**: both lenses run at the same period P, so
   the right frame `k + n`, `n = round(−G/P)` (±1 at most), is nearer in time
   to left frame `k`. No per-lens buffer matching is needed: the image stamps
   are one per request and periodic, so the right image of request `k + n`
   carries stamp `t + n·P`. The residual is `G + n·P`, at most P/2
   (−40.6 ms → right eye one frame later → −7.06 ms). Costs `n = +1` one frame
   of latency. Each eye's capture result (exposure, ISO, per-eye time) then
   comes from its own request.
3. If the judged gap still exceeds 3 ms, **restart** to re-roll the phase,
   at most 4 times, then accept the last session as it is (a restart re-rolls
   the phase, so an earlier better session cannot be restored; the log gives
   the best seen). One WARN per restart (gap, re-paired residual, attempt) and
   a final `lens phase LOCKED | ACCEPTED ...` line.
4. **Judged on**: the rear pair, whose JPEG stills take both eyes from one
   request (no re-pairing possible for them), is judged on the raw gap G; a
   pair without same-request stills (the front) on the re-paired residual.
5. **Re-lock** (`leia_scam_relock_*`, both pairs, default on;
   `debug.dxr.leia.scam_phase_relock=0` restores deciding once). The gap is
   not always fixed for a session: on one front pair it started near −25 ms
   in about half the opens and then slewed toward 0 at about 0.3 ms/s for tens
   of seconds, while the shift chosen at the start stayed +1, so the
   published pairs ended up a whole frame apart (depth that moves with the
   direction of a turn of the device). Another session drifted the other way
   from 0. Nothing assumes the gap settles, is monotonic or stays within its
   start-up value: it may cross 0 and keep going in either direction, and the
   shift walks −1 → 0 → +1 (or back) with it. After the lock decided, every
   stream request's gap goes
   on: the median of the last 15 is the gap now, and the shift moves to the
   one of −1, 0, +1 with the smallest residual, under hysteresis:
   - **margin**: the other shift must be better by at least max(P/8, 1 ms),
     i.e. the gap must be P/16 past half a period (2.1 ms at 30 fps, 1.0 ms
     at 60, 0.7 ms at 90), far above the stamps' own scatter;
   - **dwell**: better by that margin for 1 s of sensor time without a break
     (at the slew seen, about 0.3 ms of extra residual before a due switch);
   - **hold-off**: no second switch within 5 s of one (a slewing gap needs one
     per half period of slew, about a minute at 30 fps).
   A change re-pairs only: no restart, nothing held. The pairing takes the
   new shift from the next image on; the first pair under it is published
   only when both its eyes are newer than the last pair's, so a consumer never
   sees an eye repeat or go back (at most one pair is dropped at a change).
   Each eye's capture result keeps coming from its own request, so the per-eye
   capture times, where they are reported (same rules as before), stay each
   lens's own start of exposure and their difference is the residual after
   the change. The frame's own time is still its left image's stamp. One WARN per change (`lens phase
   RE-PAIRED: ... right eye +1 -> +0 frame, residual a -> b ms`), the first
   4 per open, then at most one a minute (it counts the ones it stood for);
   the 10 s pairing WARN ends with `re-lock: gap now ..., residual now ...,
   n change(s) this session`. A new session (restart, mode reconfigure, a
   still's re-phase, re-open) starts the re-lock over once its own lock
   decided. The re-lock needs both lenses' physical stamps; a HAL without
   them (lock UNKNOWN) and `scam_phase_repair=0` leave the shift alone.
6. **Copied stamps** (`leia_scam_follow_*`, default on;
   `debug.dxr.leia.scam_phase_copy_pin=0` counts them as a gap of 0, as
   before). On a pair whose sensor sync is not declared CALIBRATED, some HALs
   report ONE stamp for both lenses (usually the shared image stamp) for a
   whole session or from some point in it, while the lenses' frames still
   start apart: the gap then reads exactly 0.000 ms and says nothing. A
   request whose two lens stamps are bit-identical is therefore **no sample**
   (two stamps that differ, by however little, are a real one; on a pair
   that declares CALIBRATED sync identical stamps are a real 0):
   - copies from the start of a session: the lock decides shift 0 (the
     request's own pairing), the gap unknown; one WARN `the two lenses'
     result stamps are COPIES of one stamp ... the R-L capture gap is
     UNKNOWN; pairing PINNED to the request`;
   - 15 copies in a row in a session that had real stamps: the shift is
     **released** to 0, not extrapolated from the last real gap (its drift is
     not known to be steady, a lens can step its timing, and a stale shift is
     a whole frame wrong while 0 is the request's own pairing); one WARN
     `turned into COPIES ... pairing RELEASED to the request`;
   - real stamps again: followed again from the shift in force (one WARN
     `DIFFER again`). These WARNs are rate-limited like the re-lock's.
   While the stamps are copies the gap is unknown and the residual is
   whatever the lenses do; the tracking feed's stamps are off by up to the
   gap too. Knowing the gap there needs a source other than stamps (the image
   shift between the eyes against the device's rotation); not done yet.
   The sensor sync type is logged in the `pair v8:` line.
7. **Stamp clock jumps** (log only). The image stamps are periodic; an
   interval off the period by d that stays (a STEP) or is mirrored by the
   next one (PAIRED, as 5 / 61 ms at a 33 ms period) means the shared stamp
   was taken from another lens's clock. A whole number of periods is a
   dropped frame, not a jump. The first jump of a session gets one WARN
   (`the stamp clock STEPPED | jumped and came back by d ms`); the 10 s
   pairing WARN counts them (`image stamps: per-lens ..., n step(s) / m
   paired jump(s)`). Since phase 2 a jump also makes the shared stamp's
   lens UNKNOWN until a request with real stamps shows it again (step 8).
8. **Capture-gap estimate (phase 2)**, on a front pair whose sensor sync is
   not CALIBRATED, CPU delivery, and a camera clock the gyroscope shares
   (`ACAMERA_SENSOR_INFO_TIMESTAMP_SOURCE` = REALTIME). Default on;
   `debug.dxr.leia.scam_phase_gap_estimate=0` is phase 1 (step 6). The rear
   pair and a CALIBRATED pair are not touched by anything in this step.
   - **What it measures.** Two eyes that start their frames G apart see the
     same scene turned by the device's rotation over G. The plug-in takes a
     2x-reduced centre band of both eyes' Y planes about 12 times a second
     (the packer copies the two bands, ~150 KB, and returns), and a worker
     thread measures the band's shift between the eyes and, on the left eye,
     between consecutive samples. With the gyroscope (its own ALooper thread,
     200 Hz, started and stopped with the stream) the shift is
     `c + kappa * rate * (G + dt)`: c is the stereo parallax (constant over
     the 4 s window), kappa the image gain (pixels per radian, self-calibrated
     from the left eye's motion against the gyroscope's integrated angle;
     the intrinsics' fx / 2 is the starting value and a sign or scale
     disagreement gets one WARN), dt the pair's request distance (k frames
     x the period when both eyes' images carry one stamp per request). A
     weighted fit over the window gives G and its sigma: VALID, then HELD
     (aged) while the device is too still to measure, UNKNOWN once sigma
     passes P / 8. G is not folded into one period: a gap that drifts for
     minutes (one recorded take ramps from +23 ms to -45 ms at -0.29 ms/s)
     is measured as it is (tests: `test_scam_gap_est`, against three short
     takes and a 4-minute one, `tests/fixtures/`).
   - **Copies: the estimate drives the pairing.** While the per-lens stamps
     are copies the re-lock (step 5) follows the estimate instead of
     releasing to 0 (`... FOLLOWS the capture-gap ESTIMATE`); an estimate that
     turns UNKNOWN releases it (`... turned UNKNOWN ... RELEASED`). With real
     stamps the stamps drive it and the estimate is a cross-check only
     (`capture-gap estimate DISAGREES with the per-lens stamps`, at most one
     line per 10 s, when they differ by more than the larger of 2 ms and 3 sigma).
   - **k-frame pairing.** The shift is an integer k in
     `+-debug.dxr.leia.scam_phase_max_shift` (default 3; 1 = phase 1's
     range): the left image of request m pairs with the right image of
     request m + k, the k nearest the gap. Each eye then keeps up to k + 2
     images pending and its reader two more (5 instead of 2 pending, 7
     instead of 4 reader images at the default bound: about +5.5 MB per eye
     at 1280x960 NV12). A pair is published the moment its newer image
     arrives (no wait is added): the older eye's frames are held, so the
     delivered pair's older eye is |k| x P older than the newest frame
     (at k = 3, 30 fps: +100 ms on that eye). With one stamp per request the
     partner is counted ordinally (request m + k = the k-th distinct stamp
     after m), not by stamp arithmetic, because the shared stamp moves
     between the lenses' clocks exactly where k != 0 is needed
     (`debug.dxr.leia.scam_pair_ordinal=0` restores the arithmetic). A gap
     past the bound keeps the bound (`needs more than the pairing's bound
     ... SATURATED`, then `fits ... again`) and the pairs are reported
     UNKNOWN in the frame motion below.
   - **Frame motion** (`stereo_camera_get_frame_motion`, when the runtime
     has the slot; `debug.dxr.leia.scam_frame_motion=0` = none): for the
     frame the last wait_frame returned, the delivered pair's own gap (the
     residual G + k P; MEASURED from the two lenses' own stamps when they are
     real, else ESTIMATED with the estimate's sigma) and the late eye's
     rotation over that residual only, from the gyroscope ring, in the late
     eye's camera frame after the crop and turn. The rotation is given only
     when real gyroscope samples cover the whole span (never extrapolated)
     and the shared stamp's lens is known; a saturated pairing reports
     nothing. The call copies what the pairing recorded and reads the ring
     under its short lock.
   - **Tracking stamps** (`debug.dxr.leia.scam_track_gap_correct=0` = as
     before). While a request's per-lens stamps are copies, the tracking
     lens's physical stamp is the other lens's start when the shared clock
     is not its own: the fed stamp becomes that stamp + the estimated gap
     (either sign, any size; path `gap-corrected` in the `tracking stamp
     paths` line). Whose clock the shared stamp is comes from requests with
     real stamps (one equals the image stamp), is assumed to be the first
     listed lens until then, and is UNKNOWN after any stamp-clock jump
     (step 7) until observed again; unknown owner or estimate = the stamp is
     left as it is, counted, one line per 10 s at most.
   - The 10 s `phase 2` line gives the estimate (state, gap, sigma,
     observations, gain, worker cost), the pairing (k, bound, pending depth,
     residual, the older eye's added age), the stamp kind, ordinal pairs and
     requests lost on both eyes, the shared stamp's lens and the tracking
     stamps corrected / left unknown. One `phase 2:` WARN at open gives the
     configuration.
   - Every input is per-eye capture times, known (real stamps) or estimated
     (shared stamp + gap): two separately opened lenses with truthful stamps
     would feed the same estimator with k = 0 and dt = their stamps'
     difference.

**Early preview** (default; `debug.dxr.leia.scam_early_preview=0` restores
the wait). A start publishes its pairs as they arrive, while the lock still
measures and through every restart the lock asks for: the viewfinder is up
one lock earlier, and a restart shows as a pause of the picture (no pair for
the restart's duration; the camera stays AVAILABLE, the runtime's last frame
stays with its consumers), not as a longer wait for the first one.

- **Marked.** A pair published before the lock decided is not known to be in
  phase. It reports its two lenses' own start-of-exposure times
  (`XR_STEREO_CAMERA_CAPTURE_RESULT_EYE_CAPTURE_TIMES_BIT_DXR`) whenever the
  two differ, without waiting for the 60-frame proof the stream's later pairs
  need; its capture result is waited for up to 25 ms when the images came
  first. A pair whose two stamps are equal reports none, as always (in phase,
  or one shared stamp: not distinguishable). There is no explicit "lock not
  decided" flag in the extension; a consumer that needs both eyes of one
  moment checks the per-eye times.
- **Stills wait.** A still requested while a start is still locking waits for
  the lock (and its restarts), at most 6 s, one WARN. The JPEG still's own
  gap check and retake are unchanged.
- **Consumers of the stream** (a photo taken from a stream frame, a
  recording) are the app's to hold back: the camera app waits for per-eye
  times within 3 ms after a start (`src/pair_sync.h` there).

With `scam_early_preview=0`, while a start locks, no pair is published: the
camera stays WAITING and consumers see one clean start (~12 frames, 400 ms,
plus any restart).
After a mode reconfigure (a new session, so a new phase) the lock re-measures
and re-pairs but neither restarts nor holds frames, to keep the switch inside
its 500 ms budget. A HAL with no per-lens stamps: no lock (after 36 pairs).

**Restart level** (`debug.dxr.leia.scam_phase_restart`): `device` (rear
default) closes and re-opens the logical camera; `session` (front default)
recreates only the capture session on the open device. Both re-roll the
phase; on the rear pair the device restart measured faster (236–294 ms vs
417–420 ms). The front keeps `session` because a device restart there also
waits for the tracking lens to be released.

**Every wait is bounded and logged.** A start holds frames at most 2.5 s per
session for the lock; past it the lock gives up with a WARN naming why (no
pair arrived / pairs but no capture results / results without both lenses'
stamps) and frames flow unshifted. Every open attempt logs one WARN (first
open, watchdog re-open, retry after a policy refusal, lens-phase restart),
and so does every `openCamera` refusal (a process in the background or with
the screen off is refused with −10012); the watchdog gives up after 15 s.

**Front pair**: re-pairing only by default. A restart there stops the
tracking feed for its duration (a session restart ~200–250 ms, a device
restart more, plus the lens-free wait): each one is a CNSDK predictor reset
(gap > 70 ms); the in-app hand-over itself is kept, since a restart never
hands tracking back. `debug.dxr.leia.scam_phase_restart_front=1` enables it.

The accepted gap reaches the runtime as the per-eye capture times (once the
stamps proved independent); the 10 s WARN ends with the lock's state, shift
and accepted gap, then the re-lock's gap and residual now.

### Stills

| Still | How | Stream | Expected latency |
|---|---|---|---|
| 1280x720 / 1280x960 (both pairs) | the next stream pair, packed at the still's crop | no frame lost | ~1 frame |
| 4096x3072 (rear) | one request on the running session targeting the stream outputs **and** one JPEG output per lens (`TEMPLATE_PREVIEW`; `debug.dxr.leia.scam_still_template=zsl` for `TEMPLATE_ZERO_SHUTTER_LAG`, see *Pairing* below), then each JPEG decoded (`AImageDecoder`) and converted to NV12. Under the binned stream (45 fps by default) the request carries the full array's rate (*Rear pair: the binned sensor mode*) | binned stream: pauses ~0.4 s while the sensors switch to the full array and back; 30 fps stream: no frame lost | binned stream (measured at 59 fps): 550-590 ms to both JPEGs, 675-720 ms to READY; 30 fps stream: 290-320 ms and 390-430 ms (tablet, measured) |

- **Never a reconfigure** for a still (stage 0: 1.35 s without frames) and
  never `TEMPLATE_STILL_CAPTURE` on the live stream (a ~400 ms freeze).
- **Why JPEG.** The HAL takes exactly one YUV output per lens (a second one
  aborts it), and the runtime wants a RAW pair in GRAY8 / NV12 / BGRA8. With
  YUV stream outputs the still output per lens has to be JPEG, decoded here.
  Moving the stream outputs to PRIVATE (the AHardwareBuffer transport step)
  would allow a YUV still output instead; not this change.
- **Decode.** `AImageDecoder` is API 30; the plug-in targets API 29, so it is
  looked up in `libjnigraphics.so` at run time (an API 29 system: the JPEG
  still fails, the stream-pair stills work). The JPEGs are requested with
  `JPEG_ORIENTATION` 0 (pixels as captured, no EXIF turn) and quality 95
  (`debug.dxr.leia.scam_still_quality`); RGBA → NV12 is full-range BT.601,
  like the camera's own YUV. The JPEG round trip is lossy (quality 95), so the
  still carries `XRT_PLUGIN_STEREO_CAMERA_STILL_LOSSY_SOURCE` (runtime
  `XR_STEREO_CAMERA_STILL_SOURCE_LOSSY_BIT_DXR`); stills from stream pairs do not.
- **Speed.** The two eyes are decoded and converted on two threads, and the
  RGBA → NV12 step (`leia_stereo_camera_android_still.c`, NEON, bit-identical
  to its scalar reference) is always built `-O2`, also in a Debug plug-in.
  Host (Apple M1, the two 4096x3072 halves of a tablet still): the conversion
  went from ~100 ms per eye (the old C++ loop at -O0) to 2.5 ms; decode +
  conversion of both eyes from 350–380 ms to 117–122 ms. AImageDecoder
  decodes to RGBA at best (no YCbCr output) and the NDK has no public
  libjpeg, so a direct-to-YCbCr decode would mean shipping libjpeg-turbo: not
  done. The still log splits the time per eye (`L decode .. + NV12 .., R
  decode .. + NV12 .., in parallel`).
- **Memory.** The 4096x3072 NV12 pair is 37.7 MB, freed at `release_still`.
  While a still is decoded: the two JPEGs (~5–10 MB each), two RGBA eyes
  (50 MB each, decoded at the same time) and the NV12 pair. The rear session
  also carries two JPEG readers of 2 images each.
- `debug.dxr.leia.scam_still=0` drops the JPEG outputs (stream-pair stills only).
- A still of the default capture asked while the rear stream runs its
  1920x1440 capture is refused (BUSY): it is a cut of a capture that is not
  running.

## GPU frames (runtime `XR_DXR_stereo_camera` v9)

Built only against runtime headers that define
`XRT_PLUGIN_IFACE_HAS_STEREO_CAMERA_GPU_FRAMES` (the four v9 slots; runtime
v2.74.0 and later, which is the Android pin). A runtime older than v2.74.0 does
not know the four slots, ignores them, and gets the v8 camera unchanged. Every camera opens in CPU delivery (the
SBS NV12 frames above); only the runtime switches it, with
`stereo_camera_set_delivery`. In GPU delivery a matched pair is not packed:
both lens images stay alive and their `AHardwareBuffer`s go to the runtime by
reference (`leia_stereo_camera_android.cpp`, the platform-neutral half in
`leia_stereo_camera_android_gpu.{h,c}`, host-tested by
`tests/test_stereo_camera_android_gpu.c`).

**Which pair (stage 1).** The REAR pair only. The front pair is also the eye
tracker's lens, and in GPU delivery its tracking feed would stop (the feed
reads the left image's pixels on the CPU), so its caps offer nothing: no
`GPU_PAIRS`, no `GPU_KEEPS_TRACKING`. Keeping tracking in GPU delivery is
stage 4.

**Buffers.** Each lens gets a GPU-delivery image reader of
`debug.dxr.leia.scam_gpu_images` images (default 12), of one of two kinds
(`debug.dxr.leia.scam_gpu_kind`):

| kind | format + usage | caps / frame flag |
|---|---|---|
| `cpu_gpu` (default) | `YUV_420_888`, `GPU_SAMPLED_IMAGE \| CPU_READ_OFTEN` | `GPU_CPU_MAPPABLE` |
| `gpu` | `PRIVATE`, `GPU_SAMPLED_IMAGE` | none (GPU-only) |

The knob picks the kind only. It never switches a camera to GPU delivery, and
`debug.dxr.leia.scam_gpu=0` only withholds the capability. All three are read
once per process (caps and cameras must agree), so an A/B needs a restart of
the process that loads the plug-in.

**Budget (`max_frames_out`).** What the plug-in itself holds per lens, never
counting a frame the runtime took: 2 images waiting for their partner, 1 just
acquired, 1 in the published pair nobody fetched, 1 in the pair `wait_frame`
handed out = 5. The runtime may hold the rest: `images - 5` (7 at the
default; 0 = too few images, no GPU delivery offered). 7 is what one grant
needs under the runtime's spec v9 §5.10.3 as revised on 2026-12-04: 2 held,
2 released behind release fences that have not signalled yet, 1 pending, 1
on the runtime's camera thread, and 1 for the runtime's refinement read of a
CPU-mappable frame (6 with the `gpu` kind). The first device run used 10
images (5 for the runtime), which the revised rule no longer fits; at 10
the runtime would not offer the transport. Should the runtime hold
that many anyway, `take_gpu_frame` refuses the next one: the pair goes back to
the source at once and counts as a drop (latest-wins). Capture callbacks never
block.

**A frame.** `wait_frame` returns format `GPU_PAIR` (no planes) with the
width / height of the side-by-side frame CPU delivery would pack.
`take_gpu_frame` fills, per eye: the buffer (owned by its image, valid until
the frame is released), a buffer id (new for each buffer the first time a set
lends it, stable for the set's life; the set keeps its own
`AHardwareBuffer_acquire` reference so a pointer never names another buffer
meanwhile), the buffer set, `eye_rect` + `eye_rotation`, and the image's
acquire fence (`AImageReader_acquireNextImageAsync`; ownership to the runtime,
-1 = complete). `eye_rect` is the crop CPU delivery reads, in lens-image
pixels before the turn: the centred `crop_w x crop_h` with both offsets
rounded down to even (chroma alignment), and `eye_rotation` the clockwise turn
it applies, so cropping then turning reproduces the packed eye exactly (the
host test compares both against the packer, luma and chroma, for 0/90/180/270
and odd centring offsets). YCbCr model / range are 0 (unknown): the camera
states no encoding for its YUV streams. A frame not taken goes back at
`release_frame`.

**Buffer sets.** Every session build is a new buffer set: a delivery change,
`NEW_BUFFER_SET`, `set_mode` (in GPU delivery even a new crop of the running
capture rebuilds), a lens-phase restart, the watchdog's re-open. Building
stops the old repeating request and closes the old session before
`set_delivery` / `set_mode` returns, so no capture targets a handed-out buffer
again; what was in flight lands on readers that are no longer installed and is
dropped. The swap gives back every image of the old readers the plug-in held.
The old set is then RETIRED; its readers are freed only when the runtime gave
back its last frame of it, on the camera thread (`AImageReader_delete` joins
the reader's thread).

**Lifetime invariant.** A set's readers are deleted only when the set is
retired AND none of its frames is out. A frame stops being out in
`release_gpu_frame`, which deletes its images under the same lock in the same
critical section. So no image is deleted after its reader and no reader goes
while the runtime holds one of its images, in any order of release, retire and
close. `release_gpu_frame` runs on any thread and never waits for the camera.
A release of an unknown token (never taken, or twice) is ignored and counted.
A close with frames still out (the runtime promises it never happens) gives
them back to the source after the device closed, then frees the sets.

**Capture results and stills.** `get_capture_result` keeps working in GPU
delivery (the frame `wait_frame` returned, taken or not, until
`release_frame`), with per-eye times. Stills cut from stream pairs (the
default capture's and the stream's own) are refused with `BUSY` in GPU
delivery: they read the stream's pixels on the CPU. The rear pair's JPEG stills
come from their own outputs and keep working.

**Log.** One WARN per process with the configuration (`GPU frames (runtime
spec v9) offered on the rear pair ...`), one per buffer set (`GPU delivery:
buffer set N`), one per delivery change; the 10 s INFO stats add a `GPU frames:`
line (taken, given back, held now of the budget, refused, unknown releases,
sets opened / alive).

## Opening after a policy refusal

`openCamera` returning **−10012** is `ACAMERA_ERROR_CAMERA_DISABLED`. From
AOSP CameraService (knowledge, not verified on this OEM build) that comes
from one of three checks: a device-policy camera disable, sensor privacy, or
the caller not counting as active ("can't open camera from background"). The
runtime satellite has no foreground-service type: it may use the camera
because the binding app's while-in-use capability reaches it through
`BIND_INCLUDE_CAPABILITIES` (runtime `Client.bindService`), and right after
the app comes to the front that state lags. Device runs: the camera app's
rear open was refused for 3.7–4.9 s; the probe app mostly went straight
through.

The front pair's first `openCamera` comes later in its own start (after
the tracking hand-over and the wait for the tracking service to release its
lens), so it reaches the camera service after part of that lag has passed;
that explains a shift of up to about a second, not a 3–4 s difference. The
logs below are there to settle it.

Retry: the first retry after a refusal comes 250 ms later (was 500 ms), then
every 250 ms for 10 s, and **at once** when the camera service reports an
access-priority change (`onCameraAccessPrioritiesChanged`) or a camera
opens or closes (extended availability callbacks).

Logged for every start (WARN): each open attempt (reason, trigger, ms after
the stream start); each refusal (attempt, ms since the first refusal, and the
process state: `ActivityManager.getMyMemoryState()` importance,
`PowerManager.isInteractive()`, `KeyguardManager.isKeyguardLocked()`); the
open that got through (refusals, duration, trigger, process state); the first
published pair (ms after the stream start, first attempt, open through,
lens-phase lock time). A refusal while importance stays at 100–125 and the
screen is interactive points at the camera service's own uid state rather than
the process state.

## Watchdog

The pair counts as stalled when no frame pair has arrived for 1.5 s. A stall
can be silent: CRC recovery reports nothing. The device callbacks
(`onDisconnected`, `onError`) cover eviction and HAL restarts.

On either, the source:

1. Tears the session down.
2. Reopens with a 0.5 s → 4 s back-off.
3. Reports `SUSPENDED` from `wait_frame` meanwhile.
4. Reports `ERROR` after 15 s.

One refusal does not go through that back-off: `openCamera` returning
`ACAMERA_ERROR_MAX_CAMERA_IN_USE` (−10011) while this process still holds
another camera device open. That is an app switching pairs (front ↔ rear):
the runtime closes one pair and opens the other on two threads, and the open
comes first by 100–150 ms. The open waits for that close (at most 1.5 s) and
tries again at once, logging `openCamera(N) was refused while the other pair
was still open … tried again X ms later`. With no device of its own open,
the cameras in use are another process's and the refusal is handled as
above.

## Knobs (system properties, read by the process that loads the plug-in)

| Property | Effect |
|---|---|
| `debug.dxr.leia.scam=0` | advertise no camera |
| `debug.dxr.leia.scam_rear=0` | front pair only |
| `debug.dxr.leia.scam_size=WxH` | per-eye size (default 1280x720; captured at W×(3W/4) when the lenses list it) |
| `debug.dxr.leia.scam_track=0` | do not hand tracking over (the service then loses its camera) |
| `debug.dxr.leia.scam_swap=auto\|0\|1` | SBS eye order |
| `debug.dxr.leia.scam_track_fov_ratio=<r>` | our tracking frame's field / the tracker's own capture field (default: from the sensor-mode table, else 1) |
| `debug.dxr.leia.scam_track_fps=<n>` | the tracking service's capture rate, used to pick its sensor mode (default 90) |
| `debug.dxr.leia.scam_pose=0` | ignore the HAL's lens poses for the eye order (the block decides alone) |
| `debug.dxr.leia.scam_calib_key_prefix` | vendor key prefix of the factory block |
| `debug.dxr.leia.scam_rotate=auto\|0\|90\|180\|270` | clockwise turn of each eye (auto: the sensor orientation when the lenses are stacked along the sensor's y axis, else 0) |
| `debug.dxr.leia.scam_calib_ref=auto\|array\|WxH` | the size the factory block's intrinsics are expressed at (auto: see *Reference size*) |
| `debug.dxr.leia.scam_served_calib=0` | ignore the served display config record (provider / factory only) |
| `debug.dxr.leia.scam_modes=0` | v8: list the default mode only |
| `debug.dxr.leia.scam_max_stream=WxH` | v8: largest mode on a further stream capture (rear; default 1920x1440). The front pair never reconfigures |
| `debug.dxr.leia.scam_max_still=WxH` | v8: largest still from the JPEG output (default 4096 wide) |
| `debug.dxr.leia.scam_still=0` | v8: no JPEG still outputs (stills from stream pairs only) |
| `debug.dxr.leia.scam_still_template=preview\|zsl` | v8: template of the still request (default preview) |
| `debug.dxr.leia.scam_phase=0` | no lens-phase lock (pairs as delivered) |
| `debug.dxr.leia.scam_early_preview=0` | hold a start's pairs back until its lens-phase lock decided (the behaviour before early preview) |
| `debug.dxr.leia.scam_phase_samples=<n>` | pairs measured per session (default 12) |
| `debug.dxr.leia.scam_phase_max_ms=<ms>` | accepted lens-phase gap (default 3) |
| `debug.dxr.leia.scam_rear_fps=auto\|30\|<n>` | the rear pair's capture rate. `auto` (default) = 45 fps (`LEIA_SCAM_REAR_DEFAULT_FPS`; the listed rate of the sensors' binned whole-field mode when that is lower) when that mode is at least the capture size on both lenses, else 30 (the full array). Not the listed 59: beside the head tracker's 90 fps lens the tablet's sensors deliver only ~49 of it and starve the tracker to ~73 (*Rear pair: the binned sensor mode*). Any integer 10-120 forces that rate (59 = the binned mode's listed rate). `30` = the full array always, as before this knob existed. JPEG stills are asked at the full array's rate either way. Falls back to 30 for an open by the front pair's rules (*Rear pair: the binned sensor mode*) |
| `debug.dxr.leia.scam_still_retries=<n>` | a JPEG still whose two eyes' exposures start more than the lens-phase threshold apart is taken again after a restart of the capture, at most n times (default 2, 0 = never); then the best attempt is delivered with a WARN |
| `debug.dxr.leia.scam_still_wb=stream\|auto` | white balance of a still taken across the sensor mode switch: the stream's converged gains (default), or the HAL's AWB |
| `debug.dxr.leia.scam_still_preroll=<n>` | stream-output requests at the still's rate ahead of the JPEG request, 0-4 (default 0) |
| `debug.dxr.leia.scam_still_rephase=repair\|restart\|off` | after a still moved the stream's lens phase: measure it again and re-pair without holding a frame (default), also restart to re-roll a gap over the threshold (frames held), or only log |
| `debug.dxr.leia.scam_phase_restarts=<n>` | restarts at most (default 4) |
| `debug.dxr.leia.scam_phase_restart=session\|device` | restart level (default device on the rear pair, session on the front) |
| `debug.dxr.leia.scam_phase_repair=0` | no nearest-frame re-pairing (and no re-lock) |
| `debug.dxr.leia.scam_phase_relock=0` | decide the shift once per session, as the lock did before the re-lock (default 1: the shift follows the gap; see *Lens phase*, step 5) |
| `debug.dxr.leia.scam_phase_copy_pin=0` | per-lens stamps that are bit-identical count as a gap of 0, as before (default 1: they are no sample, a session of copies pairs at shift 0; see *Lens phase*, step 6) |
| `debug.dxr.leia.scam_phase_gap_estimate=0` | no capture-gap estimate: copied stamps release the pairing to the request as in phase 1 (default 1 on a front pair not in calibrated sync with a REALTIME camera clock; see *Lens phase*, step 8) |
| `debug.dxr.leia.scam_phase_max_shift=<k>` | the pairing shift's bound in frames, 1..8 (default 3; 1 = phase 1's -1..+1 and its pending depth); k + 2 images pending per eye |
| `debug.dxr.leia.scam_pair_ordinal=0` | pair by stamp arithmetic (t + k P within the tolerance) even when both eyes carry one stamp per request (default 1: ordinal) |
| `debug.dxr.leia.scam_frame_motion=0` | report no per-frame capture gap / rotation to the runtime (default 1 on the same pairs as the estimate) |
| `debug.dxr.leia.scam_track_gap_correct=0` | leave a copied tracking stamp as it is (default 1: + the estimated gap when the shared clock is the other lens's) |
| `debug.dxr.leia.scam_phase_restart_rear=0` / `_front=1` | restarts on the rear (default on) / front (default off) pair |
| `debug.cnsdk.record=<path>` + `debug.cnsdk.cam.stats=1` (CNSDK's own recorder properties) | while both are set when the front pair opens, every tracking frame fed to the in-app tracker is recorded in CNSDK's camera-trace formats beside the trace CNSDK writes in the same process: `<take>.cam.csv` (rows F, A, E, X and the `H,cam.*` headers) and `<take>.cam.csv.img` (160x120 block-mean thumbnails), `<take>` being the record path with `%P` = the runtime package and without `.csv`. This is the camera half the mirror latency rig (CNSDK `tools/camstat/mirror_latency.py`) needs for a take on the front pair, where CNSDK does not own the camera. `debug.cnsdk.cam.exposure_us` / `.iso` then set a manual exposure on the stereo stream (white balance pinned to daylight), as they do on CNSDK's camera. Clearing `debug.cnsdk.record` ends the recording. `mirror_app.sh` does not pull these two files: pull them from the runtime package's files dir before its clean-up (`NOCLEAN=1`) and run `mirror_app.sh - analyse <session>` |
| `debug.dxr.leia.scam_front_fps=auto\|30\|60\|<n>` | the front pair's capture rate. `auto` (default) = 60 when both lenses list the capture size at 60 fps in the HAL's custom high-frame-rate table (the tablet: 1280x960 and 1280x720), else 30. At 60 the sensors run their binned mode: a frame reaches the plug-in ~40 ms after its stamp instead of 90-130 ms, exposure is at most 16.4 ms and the readout 7.8 ms (33.1 ms / 31.2 ms at 30), and the fed tracker gets 60 samples a second. The rate falls back to 30 only on evidence against the rate itself, for that open of the stream, and the log names the reason: the camera rejects the session configuration or the repeating request at the fast rate as such, or two sessions in a row at it deliver no image (one does not: the reopen asks for the fast rate again). A refused open ("disabled by policy"), a disconnected device (an eviction) and a loss after images flowed never change the rate; every camera open (flip, resume) starts at the fast rate. Whenever the pair runs at 30 while the HAL lists 60, one WARN says so: `FRONT PAIR AT 30 FPS WHILE THE HAL LISTS 60: <reason>` |
| `debug.dxr.leia.scam_track_stamp=physical\|image\|raw` | The stamp a fed tracking frame carries. `physical` (default): the tracking lens's own PHYSICAL capture-result `SENSOR_TIMESTAMP`, the stamp of the sensor that exposed the frame. `image`: the image's stamp, which is the logical camera's and sits a session-dependent 0..10 ms (60 fps) or a drifting -18..+5 ms (30 fps) from the lens's own on the NP02J. `raw`: the image stamp, and no stopgap shift either. The STOPGAP shift (stamp moved to the middle of the exposure and of the readout, less the 8.5 ms the tracker adds itself) applies only while the loaded CNSDK has no `leia_shared_camera_sink_on_image_timed`; with it the stamp is never shifted. `mid` is the old name of the default |
| `debug.dxr.leia.scam_track_stamp_wait_ms=<ms>` | How long a fed frame is held for its lens's capture result, counted from the image's arrival. Unset (default): 8 ms. Once results prove more than 3 ms late (median of 30) a frame is no longer held **while the (image - physical) offset is stable**: its stamp is then image stamp - the last known offset. While the offset is moving (it changed by more than 0.5 ms within the last second) or is not yet proven stable (fewer than 8 results in that second), the frame still waits for its result, within the same bound, because the estimate would be wrong by as much as the offset moved. A number fixes the bound; `0` = never hold, always estimate. One WARN per session (`TRACKING STAMP this session`) and the 10 s `tracking stamp` line give the source, the offset and the measured wait; the 10 s `tracking stamp paths` line counts the frames by path (physical, held, estimated, waited-because-drifting, wait-ran-out, image, dropped), and a recording's `E` rows end with the same path as a number (`H,cam.stamp_path` names the values) |
| `debug.dxr.leia.scam_track_assumed_ms=<ms>` | what the tracker is assumed to add by itself (default 8.5015 = its fallback constants 8.33 ms exposure / 2 + 8.673 ms skew / 2) |
| `debug.dxr.leia.scam_front_exposure_us=<us>`, `debug.dxr.leia.scam_front_iso=<iso>` | measurements only: manual exposure on the front pair's stream (AE off; ISO default 400). The mirror latency rig needs a short fixed exposure (500 us) |
| `debug.dxr.leia.scam_pair_tol_ms=<ms>` | pairing tolerance between the two lenses' image stamps (default 8; always capped at 0.3 frame period) |
| `debug.dxr.leia.scam_still_quality=<50..100>` | v8: JPEG quality of the still (default 95) |
| `debug.dxr.leia.scam_hal_af=1` | v8: use the HAL's AF (continuous, tap-to-focus) instead of AF off + one distance |
| `debug.dxr.leia.scam_default_focus_d=<D>` | v8: the fixed focus distance with no focus control set (default 0.5 D) |
| `debug.dxr.leia.scam_front_controls=1` | v8: metering point + exposure compensation on the front (tracking) pair |
| `debug.dxr.leia.scam_gpu=0` | v9: offer no GPU frames (the caps advertise none); never forces GPU delivery |
| `debug.dxr.leia.scam_gpu_kind=cpu_gpu\|gpu` | v9: GPU-delivery buffers: CPU-mappable YUV (default) or GPU-only PRIVATE |
| `debug.dxr.leia.scam_gpu_images=<n>` | v9: images per lens reader in GPU delivery (default 12, at most 32); the runtime may hold n - 5 frames (one grant needs 7 with CPU-mappable buffers, 6 GPU-only) |
