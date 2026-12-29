# Android Auto speed limit on the HUD

Navigation apps on Android Auto show the posted speed limit next to the current speed, with or
without a route. The Android Auto protocol does not carry it, so this feature reads it off the
screen and puts it on the HUD in place of the OEM navigation limit. It also lets the traffic-sign
recognition (TSR) camera use navigation input when the OEM navigation is not running.

> **⚠ Advisory only.** The limit shown is read off the navigation app's screen. It can be wrong
> (a misread, or an outdated limit in the app's map data) and it can be late: after a sign
> changes it can stay up to 15 s while the new sign cannot be read, and up to 60 s if the reader
> stops. The unit (km/h or mph) comes from the country the car is in and can be wrong near a
> border. Posted signs always take precedence, and the driver remains responsible for their
> speed.
>
> **What the TSR camera gets.** Two separate things:
>
> * **The speed limit.** The camera also reads the limit in the HUD frame for its navigation
>   input. While Android Auto shows a limit, that frame carries the AA limit **in place of the
>   OEM navigation's**, with or without the OEM navigation running. The OEM limit is only the
>   fallback, used while AA shows none (or the AA limit is older than 60 s). Signs the camera
>   recognises itself still take precedence over both, as without this feature.
> * **The navigation status** (*nav data available*, country, built-up area, road class). While
>   the OEM navigation is running, the shim leaves this alone: the camera gets the OEM
>   navigation's own values. Only while the OEM navigation is *not* running (no nav SD card, or
>   its engine stopped) does the shim send it, checking every 15 s, with only what it knows:
>   *nav data available* and the current country, built-up area 0 and road class "unknown".
>   When the OEM navigation starts, the shim stops sending and the OEM navigation's own signal
>   takes over.

## How it works

```
AA video overlay (/dev/fb1)
   │  aa_splimit — separate process, SCHED_IDLE, only while AA is on screen
   ▼  the number, on the nav16 socket
libpatch-blmjciaapa
   │  unit: km/h, or mph in GB / US           ◄── country from GPS (speed_limit/countries.bin)
   ├─ hud_transport=svcnavi → svcjcinavi merge: AA limit while current, else the OEM nav limit
   └─ hud_transport=vbs     → written into the HUD frame directly
   while the OEM nav engine is not running (on a change, and once a minute):
      nav data available + current country → TSR camera
```

* **Reader** (`aa_splimit`): twice a second it copies one small window around the sign from the
  video overlay, checks the sign outline and reads the digits; if nothing changed since the last
  tick it stops there. A new value is committed after two equal reads (usually under a second). When the sign
  moves (layout change, the speed box resizing) it searches a wider area at once; while no sign is
  shown it searches every 1.5 s, slowing to every 6 s. The same sign, visible but momentarily
  unreadable, keeps the value; an unreadable sign with different digits clears it at once, and it
  clears ~4 s after the sign is gone. If its own CPU share ever exceeds 1 %, it polls less often.
  It recognises AA by its app bar, which tells the screen design apart (see Android Auto screen
  designs); `coolwalk` is checked first on every tick, and on a `cielo` screen that check stops
  after one sample per screen edge.
  Its sizes follow the AA screen density (see Screen density). It does nothing while the overlay
  is hidden or shows something other than AA (e.g. the backup camera). It needs no arguments
  and logs to the running log (see Logs); a release build writes no files.
* **Values**: any multiple of 5 from 5 to 180 (`values` in `flavor.conf`); anything else is
  treated as a misread.
* **Freshness**: the reader repeats the current limit every 20 s. If it stops, the shim drops
  the limit after 60 s and the OEM navigation limit (if any) comes back. If jciAAPA itself stops
  without clearing it, svcjcinavi drops it after 180 s. Each new AA session starts with no limit.
* **Unit**: never read from the screen. It follows the country the car is in, so it changes at a
  border (checked every 15 s): mph in GB, the US and the places that post mph (Puerto Rico,
  US Virgin Islands, Guam, American Samoa, Northern Marianas, Isle of Man, Jersey, Guernsey, the
  Bahamas, the Cayman Islands, Turks and Caicos, British Virgin Islands, Belize), km/h in the other
  stored countries and in Mexico. Anywhere else the last unit is kept. Before the first GPS fix it
  comes from the car's market setting: mph for a US or UK car, otherwise km/h.
* **Country**: looked up from the GPS position in `speed_limit/countries.bin` next to the shim (about
  150 KB; ~1 km at land borders, ~100 m where the unit changes across one, ~10 km along coasts;
  the source map itself is a few hundred m off along some rivers, e.g. at Eagle Pass). The shim maps it read-only only when
  `aa_speed_limit = true`, so only the borders near the car are ever read. Stored are the
  countries the TSR camera supports, and the mph places above and Mexico for the unit only
  (reported to the camera as unknown); elsewhere the country is
  reported as unknown, as the OEM navigation does before it knows one. A missing or damaged file
  is logged and leaves the country unknown and the unit the market setting's. The file is
  generated by `mazda/tools/mkcountries.py` from [Natural Earth](https://www.naturalearthdata.com/) admin-0
  countries v5.1.2 (public domain); see Regenerating `countries.bin` below.

## Flavours

A flavour describes one navigation app: `speed_limit/<flavour>/flavor.conf` plus the app's digit
templates (`<digit>.pgm`, further examples `<digit>_1.pgm`, `<digit>_2.pgm`, …; 12×20 greyscale).
`flavor.conf` has a `priority` line (lower is tried first) and one section per sign design the app
draws. The reader knows two sign outlines, a red ring and a dark-framed rectangle. A flavour whose
signs use one of them is only a folder: no code and no rebuild (see Adding a flavour). A sign of
any other shape needs a new style in the reader.

### Android Auto screen designs

Android Auto has changed its screen layout, and the app's sign moves with it:

| design | how the reader recognises it |
|---|---|
| `coolwalk` | the 2023 design (and the bottom bar before it): the app bar on a dark strip along a screen edge (left, right or bottom) |
| `cielo` | the 2026 redesign: the map runs to the screen edges, the screen corners are black, and the app bar floats a few px in from an edge, white or near-black with the theme |

The reader checks `coolwalk` first on every frame: the `cielo` check also passes on a `coolwalk`
screen, whose dark rail looks like a dark floating bar.

A sign's `[section]` describes it on the `coolwalk` design. A `[section:<design>]` after it holds
only what differs on that design (any key; `google_maps` needs only `anchors`); every other key, and
the templates, are the `[section]`'s. On each design the reader looks only for that design's
signs: its own sections, and the plain ones that have none for it. A flavour without a `:cielo`
section still works on the redesign, at its plain anchors, or found by the band search. In
`google_maps`:

```ini
[eu:cielo]
anchors     = 716,445 716,412 455,412 455,384
```

| flavour | signs | status |
|---|---|---|
| `google_maps` | `[eu]` red ring, `[us]` black-framed rectangle with "MPH" | EU from real frames; US geometry from a real capture, digits from the EU sign |
| `waze` | `[eu]` orange-red ring | EU geometry from real frames; no US sign or `:cielo` section yet |

Every folder under `speed_limit/` with a `flavor.conf` runs. `aa_speed_limit_flavors` lists the ones
tried first, in that order (`waze,google_maps`); the rest follow by their `priority`, then by name, so a
flavour added later runs without changing the list. Left empty (default), all go by `priority`.
The first flavour that reads the sign wins; a later one only gets a sign every earlier one fails
to read. The order sets which flavour starts first; after that the reader locks on the flavour
that reads, and tries it first for as long as it keeps reading. The lock moves to another flavour
only when that one reads the sign twice in a row, so one stray read does not take it, and driving
with an app listed second costs one changeover, not a detour on every check. The reader logs what is
installed and the order, e.g. `flavours installed: google_maps(10), waze(20)` and
`start: SCHED_IDLE, flavours google_maps,waze`, and each move of the lock, e.g.
`flavour lock: waze/eu -> google_maps/eu`.

Digit templates in the flavour folder are captured from the car's screen; they always win. A digit
with none falls back to `seed/<digit>.pgm`, rendered in the app's font, until a captured one is
added (see Training data). `google_maps` has captured 0, 1, 2, 3, 5, 6, 7, 8, 9 and a seed for 4;
`waze` has captured 0 and 5 and seeds for the rest (Roboto Medium). The
reader logs which is which, e.g. `10 templates (digits '012356789', seeds '4')`.

### Screen density

The phone draws AA at the density (`<density>`, dpi) and pixel aspect ratio (`<par>`, × 10⁴)
of the `800x480` `<resolution>` in the AA attribute XML, so the sign's size and position follow
them. Every flavour's numbers are measured at density 141 and par 10670, what the XMLs in
`resources/` set. The reader scales them to the XML the unit uses: heights by density / 141,
widths by density / 141 × 10670 / par, and positions (`anchors`, `band`) from the nearer screen
edge. The AA app-bar check scales the same way. At 141 and 10670 nothing changes.

The screen image itself is not stretched back. Each digit is cut out at the scaled size and
resampled to the templates' 12×20, which undoes the stretch, so one set of templates serves every
density. A digit that does not read is also tried in quarter-pixel steps around its cut (up
to 0.75 px sideways, 0.25 px up and down) and the best match counts: on a narrow digit, half a
pixel is enough to miss `ncc_min`. A digit that reads as cut is left alone.

jciAAPA loads `/etc/aap_system_attributes.xml` on units that boot `sm_WCP.conf` (WCP boards) or
with `wireless = true`, and `/etc/aap_system_attributes_UCP.xml` otherwise; the reader picks the
file the same way. Only the `<par>` inside the `800x480` `<resolution>` counts; without one the
reader uses 10670, the 7" panel's ratio. An XML that cannot be read, or has no `800x480` density,
leaves the numbers as written, with a warning in the log.

The reader reads the XML once, at start. After changing it, restart jciAAPA (the phone takes the
density when the session starts) and tell the reader to read it again:

```sh
kill -HUP $(pidof aa_splimit)
```

Only the boot-started reader reloads on `SIGHUP`. A run started by hand (`--flavor`, `--once`,
`--raw`, `--harvest`, `--snap`) ends on it instead, as it does when its ssh session closes.

## Files

| File | Goes to |
|---|---|
| `mazda/build/release/libpatch-blmjciaapa.so` | `/data_persist/oem-aa-mod/` |
| `mazda/build/release/libpatch-svcjcinavi.so` | `/data_persist/oem-aa-mod/` |
| `mazda/build/tools/aa_splimit` | `/data_persist/oem-aa-mod/` (mode 0755) |
| `resources/speed_limit/google_maps/` | `/data_persist/oem-aa-mod/speed_limit/google_maps/` |
| `resources/speed_limit/waze/` | `/data_persist/oem-aa-mod/speed_limit/waze/` |
| `resources/speed_limit/countries.bin` | `/data_persist/oem-aa-mod/speed_limit/` |
| `resources/speed_limit/sm.conf.snippet` | pasted into the boot manifest |

Build:

```sh
make -C mazda blmjciaapa svcjcinavi aap_service build/tools/aa_splimit
```

Release builds log errors only. For a test build, add
`EXTRA_CXXFLAGS='-DLOG_LEVEL=LOG_LEVEL_VERBOSE'` (see Logs).

## Configuration

```
# false (default) = nothing runs
aa_speed_limit = true
# optional: flavors tried first, in this order; the other installed ones follow
aa_speed_limit_flavors = google_maps
# the limit goes out with the HUD guidance, so the HUD must be on
hud = true
# merge with the OEM nav limit (works with or without the SD card)
hud_transport = svcnavi
```

`hud_transport = svcnavi` needs `libpatch-svcjcinavi.so` preloaded into the `jcinavi` service
(the `jcinavi` step in [installation.md](installation.md), section 2). Without it the OEM
navigation service passes the shim's frames through unmerged, and the HUD can show a wrong speed
limit. A unit without that preload uses `hud_transport = vbs`.

## Install

From the build host, over the USB-ethernet link (user `cmu`, password `jci`; `HEAD_UNIT_IP` is the unit's address on that link):

```sh
scp mazda/build/tools/aa_splimit mazda/build/release/libpatch-blmjciaapa.so \
    mazda/build/release/libpatch-svcjcinavi.so cmu@HEAD_UNIT_IP:/tmp/
scp -r resources/speed_limit/google_maps resources/speed_limit/waze resources/speed_limit/countries.bin cmu@HEAD_UNIT_IP:/tmp/
```

On the head unit (`ssh cmu@HEAD_UNIT_IP`). The binaries may be in use, so each is copied
under a new name and renamed into place; the running copies keep working until the reboot.

```sh
cd /tmp
mkdir -p /data_persist/oem-aa-mod/speed_limit/google_maps
mkdir -p /data_persist/oem-aa-mod/speed_limit/waze
cp -a /tmp/aa_splimit /data_persist/oem-aa-mod/aa_splimit.new
chmod 0755 /data_persist/oem-aa-mod/aa_splimit.new
mv /data_persist/oem-aa-mod/aa_splimit.new /data_persist/oem-aa-mod/aa_splimit
cp -a /tmp/libpatch-blmjciaapa.so /data_persist/oem-aa-mod/libpatch-blmjciaapa.so.new
mv /data_persist/oem-aa-mod/libpatch-blmjciaapa.so.new /data_persist/oem-aa-mod/libpatch-blmjciaapa.so
cp -a /tmp/libpatch-svcjcinavi.so /data_persist/oem-aa-mod/libpatch-svcjcinavi.so.new
mv /data_persist/oem-aa-mod/libpatch-svcjcinavi.so.new /data_persist/oem-aa-mod/libpatch-svcjcinavi.so
cp -a /tmp/google_maps/. /data_persist/oem-aa-mod/speed_limit/google_maps/
cp -a /tmp/waze/. /data_persist/oem-aa-mod/speed_limit/waze/
cp -a /tmp/countries.bin /data_persist/oem-aa-mod/speed_limit/countries.bin.new
mv /data_persist/oem-aa-mod/speed_limit/countries.bin.new /data_persist/oem-aa-mod/speed_limit/countries.bin
sync
reboot
```

Set `aa_speed_limit = true` in `/data_persist/oem-aa-mod/libpatch.conf`. For boot start, paste
`sm.conf.snippet` into the manifest the unit boots (`sm.conf` or `sm_WCP.conf`;
`mount -o remount,rw /` first) and reboot. With `hud_transport = svcnavi`, the same manifest
must also preload `libpatch-svcjcinavi.so` into `jcinavi` (see Configuration). For a first test it can also be started by hand:

```sh
setsid /data_persist/oem-aa-mod/aa_splimit < /dev/null > /dev/null 2>&1 &
```

Stop it with `kill $(pidof aa_splimit)`.

## Logs

The reader logs to the running log as `aa_splimit[<pid>]`, with the usual levels. A release build
logs errors only (e.g. no flavour installed, the overlay cannot be opened). A build with
`EXTRA_CXXFLAGS='-DLOG_LEVEL=LOG_LEVEL_VERBOSE'` also logs, at Debug: the start and the flavours,
each sign's templates, the AA density (`AA density 141 par 10670, from
/etc/aap_system_attributes.xml (WCP board)`, and each sign's scaled size at any other than
141 / 10670), `LIMIT <n>` on every change, and every 5 minutes a `stats:` line with its
own CPU share.

On the car, `aa_splimit --once` prints what it reads on the screen right now and exits; it can run
next to the boot-started one:

```
tick: read raw=50 digits='50' conf=1.00 at=(710,445) 1.02 ms
```

`aa_splimit -h` lists the other options (`--harvest`, `--snap`, see Training data).

Without `--conf` or `--data`, the reader first looks next to its own binary: a `libpatch.conf`
there is used instead of `/data_persist/oem-aa-mod/libpatch.conf`, and a `speed_limit/` folder
there instead of `/data_persist/oem-aa-mod/speed_limit/`, each on its own. A copy run from
another folder (say `/tmp/test/aa_splimit` with its own `libpatch.conf` and `speed_limit/`) needs
no options that way. The installed reader is already next to both, so nothing changes for it.
The debug build logs the paths taken: `conf …, data …`.

## Test

### 1. Nav SD card out — Android Auto only

Reboot with the card removed, connect the phone, drive with Google Maps on screen.

* **HUD**: shows the limit from the AA screen, with or without a route.
* **TSR**: the camera gets the AA limit as its navigation limit. With the nav SD card out, it is
  also told nav data is available, with the current country (no road data; see the note at the
  top).
* **Reader** (verbose build, running log): `aa_splimit[…] Debug … LIMIT 50` on each change, a
  `stats:` line every 5 minutes. `aa_splimit --once` prints `read raw=50 …` while the sign shows,
  `hidden` while AA is not on screen, `gate-fail` on the backup camera.
* **Shim log** (Debug lines, verbose build only):
  * `HUD: speed limit: AA 50 (unit 1) -> HUD` on each change
  * `TSR: tsr: car destination 3: km/h until the first fix` (2 = NA (US), 3 = EU, 4 = UK)
  * `TSR: tsr: country borders /data_persist/oem-aa-mod/speed_limit/countries.bin`
  * `TSR: tsr: first GPS fix type … utc … lat … lon …`: check lat/lon are not swapped
  * `TSR: tsr: country 0 -> 60 (km/h), lat … lon …`
  * `TSR: tsr: NAV_DATA_AVAILABLE=1 country=60 sent (rc=0)` (60 = Czech Republic)
* **svcjcinavi log**: `MERGE: AA speed limit 0 -> 50 (unit 2)` (the HUD frame numbers the units
  differently from the shim's line above: km/h is 2 here)

### 2. Nav SD card in — merge

Insert the card and reboot. With AA showing a limit, the HUD shows the AA limit. When the AA sign
goes away (or AA leaves the screen for more than ~4 s), the OEM navigation limit comes back. The
shim logs `tsr: OEM nav engine running, nav signal left to it` and stops reporting nav availability
itself.

### 3. Layouts

Check the full-screen map, split screen, and the app bar on the left and at the bottom. The
anchors cover the left-bar layouts; other positions are found by the search (`LIMIT` still
appears, slightly later after the sign moves).

## Training data

A debug build (`LOG_LEVEL` debug or verbose) keeps what could become a template in
`speed_limit/new/<flavour>/`, across reboots; a release build writes nothing:

* `<digit>_<n>.pgm`: a digit that was read through a seed (not yet captured from the car), with
  the sign it came from as `<digit>_<n>.ppm`; up to 3 per digit, one per newly shown value.
* `unread_<n>.ppm`: a sign that stayed unreadable (other than the one already showing), with its
  digits as `unread_<n>_d<k>_<digit|x>.pgm`; up to 10.

Free slots are counted on disk, so it stops when full and goes on once the files are collected.
It writes only on such a find, a few KB each. To collect, from the build host:

```sh
scp -r cmu@HEAD_UNIT_IP:/data_persist/oem-aa-mod/speed_limit/new .
```

A good `8_1.pgm` becomes the template as `speed_limit/<flavour>/8.pgm`.

`--harvest DIR` (usually in `/tmp`, set in the sm.conf `args`; the HUD keeps working) saves
everything, for debugging: for every new value and
every unreadable sign (at most one per 10 s, up to 100) the sign window as
`NNNN_<flavour>-<sign>_read|unk.ppm`, and each digit as `NNNN_<flavour>-<sign>_d<k>_<digit|x>.pgm`.
To use a real digit as a template, copy it to `speed_limit/<flavour>/<digit>.pgm` (or `<digit>_1.pgm`,
… next to an existing one); from then on that digit's seed is not used. `--snap DIR` saves full
frames, every 30 s, up to 20 (~1.2 MB each; use the SD card, not `/tmp`).

## Adding a flavour

A new navigation app needs no code if its speed-limit sign has one of the two outlines the
reader knows. Both need one to three dark digits on a white inside:

* `eu_ring`: a red ring around a white disc, the digits inside it.
* `us_rect`: a white rectangle with a dark frame, the digits at the top and a smaller unit line
  (e.g. "MPH") under them.

Anything else (another shape, light digits on a dark sign) needs a new style in
`mazda/tools/aa_splimit.cpp`.

The steps below build a flavour (called `myapp` here) from the car's own screen. Every run is
started by hand next to the boot-started reader: with `--flavor` it sends nothing to the HUD
and leaves the installed setup alone, even with `aa_speed_limit = false`. A verbose build logs
what it sees (see Logs). Stop a run with Ctrl-C.

### 1. Capture frames

With Android Auto showing the app and a speed limit, on the head unit:

```sh
mkdir -p /tmp/snap
/data_persist/oem-aa-mod/aa_splimit --flavor google_maps --snap /tmp/snap
```

It saves the full screen every 30 s, while AA is on screen, whatever the flavour reads (`google_maps`
is only there so the reader has something to load). Switch through every layout you use: the
full-screen map, the split screen, and the app bar at the bottom. Three or four frames are
enough (~1.2 MB each), so stop it before `/tmp` fills up.

Capture at AA density 141 and par 10670 (see Screen density), what every `flavor.conf` is
measured at. On a unit whose XML sets other values, set those two for the capture, restart
jciAAPA, and put the originals back afterwards. Then, from the build host:

```sh
scp -r cmu@HEAD_UNIT_IP:/tmp/snap .
```

### 2. Measure the sign

The frames are 800×480 PPM images: the screen as the head unit shows it, which is what every
number in `flavor.conf` is measured in. Open one in an image editor that shows pixel
coordinates and measure:

* `size`: the outer width × height of the ring or frame. The outline is found within ±20 %.
* `digit_h`: the height of one digit, to the pixel.
* `digit_pitch`: from the left edge of one digit to the left edge of the next, in a two-digit
  value, to the pixel. It splits digits that touch.

  These two also set how each digit is cut out for the template comparison, so they need to be
  exact. Measured on 60 real `google_maps` signs (`digit_h` 16, `digit_pitch` 11): `digit_h` 14 to
  20 and `digit_pitch` 9 to 13 read every sign; `digit_h` 13 read 49 of them, 21 read 15,
  `digit_pitch` 8 read 13; `digit_h` 12 and `digit_pitch` 14 read none. A wrong value gives no
  read, never a wrong value. After changing either, harvest the templates again (step 4): templates cut with
  the old values no longer match.
* `anchors`: the centre of the sign in each layout, `x,y`, up to 8.
* `band`: a rectangle `x0,y0,x1,y1` that holds the whole sign, outline included, everywhere it
  can be. It is searched when the sign is at none of the anchors, so a sign that moves (a box
  that widens with its text, an app bar that can be at the side or the bottom) is still found.

### 3. Write `flavor.conf`

Make a folder `myapp/` with a `flavor.conf`. A ring sign needs only the geometry; for the
numbers, use your own measurements, not these:

```ini
# Waze: the speed-limit sign at ... (where it sits, in which layouts)
priority    = 20

[eu]
style       = eu_ring
size        = 40x40
digit_h     = 18
digit_pitch = 12
anchors     = 60,400 60,370
band        = 0,200,400,480
```

`resources/speed_limit/google_maps/flavor.conf` is a complete, commented example with both sign kinds.

| key | where | value | default |
|---|---|---|---|
| `priority` | before the first section | order after the flavours listed in `aa_speed_limit_flavors`; lower is tried first | 100 |
| `[name]` | | starts a sign design; the name (up to 31 characters) is used in the logs, the harvest file names and the template subfolder. A flavour can have several, e.g. `[eu]` and `[us]` | — |
| `[name:design]` | after `[name]` | `name` on another AA screen design (`cielo`): only the keys that differ; see Android Auto screen designs | — |
| `style` | section | `eu_ring` or `us_rect` (anything else makes the flavour unusable) | `eu_ring` |
| `size` | section | outer ring / frame `W`x`H`, px; 8 to 114 | `34x37` |
| `digit_h` | section | digit height, px; at least 4 | 16 |
| `digit_pitch` | section | digit advance, px; at least 2 | 11 |
| `anchors` | section | sign centres `x,y x,y …`, up to 8 | none: search only |
| `band` | section | search rectangle `x0,y0,x1,y1` | `300,330,800,470` |
| `values` | section | `step min max`: what can be a limit; anything else is a misread. A `min` under 5 is taken as 5, a `max` over 250 as 250 | `5 5 180` |
| `ncc_min` | section | a digit is read when its best template matches at least this well (0 to 1)… | 0.70 |
| `ncc_margin` | section | …and beats the best other digit by at least this much | 0.06 |
| `red` | section | `eu_ring` ring colour, HSV: hue ≤ `lo` or ≥ `hi`, saturation ≥, value ≥. With both styles, its saturation and value also define a coloured pixel: a sign whose inside is more than 10 % coloured is rejected | `14 241 90 70` |
| `black` | section, `us_rect` | frame colour, HSV: value ≤, saturation ≤ | `80 110` |
| `white` | section | inside colour, HSV: saturation ≤, value ≥ | `70 140` |

Colours are HSV with all three on 0 to 255 (hue 0 is red and wraps at 255). The defaults fit
the usual sign colours; change them only if the outline is not found in step 5. In this file a
`#` starts a comment anywhere on a line (unlike `libpatch.conf`). An unknown key is logged and
skipped. A bad `style`, a value that does not parse (`ncc_min = 0,7` is not 0.7), an anchor list
with a pair that does not parse, a `band` outside the 800x480 screen, an `ncc_min` outside 0.5 to 1
or an `ncc_margin` outside 0 to 0.5, or an out-of-range size, digit or value line leaves the whole
flavour out, logged as `bad flavor.conf`. A `values` minimum under 5 is raised to 5 (the shim takes
nothing lower). In total the reader takes at most 8 sign designs over all its flavours; a flavour
that does not fit is logged and skipped.

### 4. Digit templates

With no templates the reader still finds the sign, but reads no digit. That is enough to
harvest the digits from the car. Copy the folder over and run it with `--harvest`. On the head
unit:

```sh
mkdir -p /tmp/speed_limit /tmp/harvest
```

From the build host:

```sh
scp -r myapp cmu@HEAD_UNIT_IP:/tmp/speed_limit/
```

On the head unit, then drive past as many different limits as you can:

```sh
/data_persist/oem-aa-mod/aa_splimit --data /tmp/speed_limit --flavor myapp --harvest /tmp/harvest
```

`--data /tmp/speed_limit` keeps the trial flavour out of the installed `speed_limit/` folder. The
running log of a verbose build should show `sign myapp/eu: eu_ring 40x40, 2 anchors, … 0 templates`. For each sign it saves
the sign as `NNNN_myapp-eu_unk.ppm`, and its digits, cut out and scaled the way the reader
compares them, as `NNNN_myapp-eu_d<k>_x.pgm` (`k` = position from the left, `x` = not read).
It saves at most one sign every 10 s, up to 100. Collect them with
`scp -r cmu@HEAD_UNIT_IP:/tmp/harvest .`, look at each `.ppm`, and copy a clean digit
under its name: the `5` of a 50 sign, `0003_myapp-eu_d0_x.pgm`, becomes `myapp/5.pgm`. More
examples of the same digit go in as `5_1.pgm`, `5_2.pgm`, … (up to 128 templates per sign
design).

Templates are 12×20 binary greyscale PGM. Brightness and contrast do not matter; the shape does.
The reader looks first in `myapp/<section>/` (e.g. `myapp/eu/`, for a design whose digits differ)
and falls back to `myapp/` when that has none. A value with a digit that has no template stays
unread. A digit the car has not shown yet can be stood in for by `seed/<digit>.pgm` (see
Flavours), in the same format and framing as a harvested digit.

### 5. Check

Copy the templates into `/tmp/speed_limit/myapp/` as in step 4 and, with the sign on screen:

```sh
/data_persist/oem-aa-mod/aa_splimit --data /tmp/speed_limit --flavor myapp --once
```

* `tick: read raw=50 digits='50' …`: read.
* `tick: ring …`: the sign was found, but not read: a digit without a template, a value outside
  `values`, or `ncc_min` / `ncc_margin` too strict for it (`conf=` is the weakest digit's
  score).
* `tick: ring … digits='???'` or `digits=''`: the digits could not be cut out at all. The usual
  cause is a wrong `digit_h` or `digit_pitch` (step 2).
* `tick: none`: the outline was not found. Check `size`, the anchors and `band`, then the
  colours.
* `tick: gate-fail`: the overlay shows something without AA's app bar, of either design (see
  Android Auto screen designs).
* `tick: hidden`: AA is not on screen.

### 6. Install

When it reads every value, copy `myapp/` to `/data_persist/oem-aa-mod/speed_limit/myapp/` as in
Install. It runs by its `priority` after any flavours listed in `aa_speed_limit_flavors`; add it to
that list only to try it earlier. A debug build then keeps on collecting what it reads through a seed or fails to
read (see Training data). To share it, add the folder under `resources/speed_limit/`.

## Regenerating `countries.bin`

The border file is built from Natural Earth's admin-0 countries, version 5.1.2 (public domain,
<https://www.naturalearthdata.com/>):

```sh
curl -LO https://raw.githubusercontent.com/nvkelso/natural-earth-vector/v5.1.2/geojson/ne_10m_admin_0_countries.geojson
python3 mazda/tools/mkcountries.py ne_10m_admin_0_countries.geojson resources/speed_limit/countries.bin
sha256sum resources/speed_limit/countries.bin
# 6b9a7aa967df9c1f9558ee090769108d880089a40b9122894123b312f85f5332
```

The same input gives the same file byte for byte. `test/country_test` checks it (CI runs it).

## Disable

`aa_speed_limit = false` and reboot. The reader exits at start, and the shims behave exactly as
without the feature, except for one fix that applies either way: each new AA session starts the
HUD output empty instead of re-sending the previous session's last maneuver.

## Open points

* The US sign is read with the EU sign's digits until real US frames are harvested.
* 4 reads from a seed until the car shows it.
* Bottom-bar layouts are found by search only, until there are frames to take anchors from.
* `cielo`: recognised and read from full-screen map and split-screen frames with the app bar on
  the left; the app bar on the right or at the bottom is checked the same way, but not yet
  against real frames.
* While the OEM navigation owns the GPS, the position is not updated, so the country (and unit)
  stays at the last fix taken before it started.
* Screen density: checked on real frames at 141 / 10670 (the car's own captures) and at
  153 / 15880 (Google Maps and Waze screenshots from a wide-screen kit, every sign read: 40, 50 and
  120 on Google Maps, 50 on Waze; the Waze flavour was built from those same Waze frames). Other densities and par values are not yet
  checked against frames captured at them.
