#!/bin/bash
# MallVR - Pac-Man VR (1996 prototype, SU3000 / PIX2000E) launcher for Linux.
# Translates play.ps1 + games.ps1 for PACMAN3K: locates PACMAN/PACMAN.EXE by SHA-1,
# rips CdMap tracks from PACMAN.CUE/.BIN if present, writes logs/pacman3k.conf,
# sets the VPIX_* environment variables, and runs DOSBox-X.
#
# Overridable: DOSBOX (default ./src/dosbox-x), GAMES (./games),
#              HOOKS (../hooks/PACMAN3K.hooks), LOGS (./logs), SETTINGS (./settings)
set -u

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
DOSBOX="${DOSBOX:-$ROOT/src/dosbox-x}"
GAMES="${GAMES:-$ROOT/games}"
HOOKS="${HOOKS:-$ROOT/../hooks/PACMAN3K.hooks}"
LOGS="${LOGS:-$ROOT/logs}"
SETTINGS="${SETTINGS:-$ROOT/settings}"
WANT_SHA1=e9b8d253bf8a53edfe4d26ad9f6ee5a520a79848

die() { echo "play_pacman3k.sh: $*" >&2; exit 2; }
[ -x "$DOSBOX" ] || die "no DOSBox-X at $DOSBOX (build it first, or set DOSBOX=...)"
[ -r "$HOOKS" ]  || die "no hook table at $HOOKS (it is hooks/PACMAN3K.hooks in the MallVR files; set HOOKS=...)"

# Locate <drive C root>/PACMAN/PACMAN.EXE matching the 1996 prototype SHA-1
EXE=""
while IFS= read -r f; do
    [ -n "$f" ] || continue
    if [ "$(sha1sum "$f" | cut -d' ' -f1)" = "$WANT_SHA1" ]; then EXE="$f"; break; fi
done < <(find "$GAMES" -type f -iname 'PACMAN.EXE' -ipath '*/PACMAN/PACMAN.EXE' 2>/dev/null)
[ -n "$EXE" ] || die "Pac-Man VR (1996 prototype) not found under $GAMES (SHA-1 $WANT_SHA1; press GET GAMES for PAC-MAN VR PROTOTYPE)"

GAMEDIR="$(dirname "$EXE")"
DRIVEC="$(dirname "$GAMEDIR")"

# Empty CD-ROM drive F: (PACMAN3K does not set Cd, so F: mounts emptycd)
mkdir -p "$ROOT/emptycd"

# Disc-check signature: games.ps1 sets VersionOf = 'PAC' and no CdSig, so read CODE|NAME from PACMAN.INF if present
INF="$(find "$GAMEDIR" -maxdepth 1 -type f -iname 'PACMAN.INF' | head -n1)"
SIG=""
if [ -n "$INF" ]; then
    C="$(tr -d '\r' < "$INF" | awk 'toupper($1)=="CODE"{ $1=""; sub(/^ +/,""); print; exit }')"
    N="$(tr -d '\r' < "$INF" | awk 'toupper($1)=="NAME"{ $1=""; sub(/^ +/,""); print; exit }')"
    SIG="$C|$N"
fi

# Rip CdMap tracks ('1:4,2:6') from PACMAN.CUE + .BIN into settings/cd_PACMAN3K/TRACKnn.WAV once
RIP_DIR=""
GAME_ARGS="/t+"
CUE="$(find "$GAMES" -type f -iname 'PACMAN.CUE' 2>/dev/null | head -n1)"
if [ -n "$CUE" ]; then
    BIN="${CUE%.*}.BIN"
    if [ ! -f "$BIN" ]; then
        BIN="$(find "$(dirname "$CUE")" -maxdepth 1 -type f -iname '*.BIN' | head -n1)"
    fi
    if [ -n "$BIN" ] && [ -f "$BIN" ]; then
        OUT_CD="$SETTINGS/cd_PACMAN3K"
        mkdir -p "$OUT_CD"
        if python3 - "$CUE" "$BIN" "$OUT_CD" "1:4,2:6" 2>/dev/null << 'PYEOF'
import os, re, struct, sys

cue_path, bin_path, out_dir, cd_map = sys.argv[1:5]
starts = {}
cur_track = None
with open(cue_path, "r", encoding="utf-8", errors="ignore") as f:
    for raw in f:
        line = raw.strip()
        m = re.match(r"^TRACK\s+(\d+)", line, re.I)
        if m:
            cur_track = int(m.group(1))
        else:
            m = re.match(r"^INDEX\s+01\s+(\d+):(\d+):(\d+)", line)
            if m and cur_track is not None:
                mm, ss, ff = int(m.group(1)), int(m.group(2)), int(m.group(3))
                starts[cur_track] = (mm * 60 + ss) * 75 + ff

bin_size = os.path.getsize(bin_path)
ordered_tracks = sorted(starts.keys())
next_frame = {}
for idx, tr in enumerate(ordered_tracks):
    if idx + 1 < len(ordered_tracks):
        next_frame[tr] = starts[ordered_tracks[idx + 1]]

with open(bin_path, "rb") as fin:
    for item in cd_map.split(","):
        if ":" not in item:
            continue
        t = int(item.split(":", 1)[1])
        if t not in starts:
            continue
        wav_path = os.path.join(out_dir, f"TRACK{t:02d}.WAV")
        part_path = wav_path + ".part"
        if os.path.isfile(wav_path):
            continue
        offset = starts[t] * 2352
        if t in next_frame:
            nbytes = max(0, (next_frame[t] - starts[t]) * 2352)
        else:
            nbytes = max(0, bin_size - offset)
        fin.seek(offset, os.SEEK_SET)
        rem = nbytes
        with open(part_path, "wb") as fout:
            header = struct.pack(
                "<4sI4s4sIHHIIHH4sI",
                b"RIFF", nbytes + 36, b"WAVE", b"fmt ", 16,
                1, 2, 44100, 176400, 4, 16, b"data", nbytes
            )
            fout.write(header)
            while rem > 0:
                chunk = fin.read(min(1048576, rem))
                if not chunk:
                    break
                fout.write(chunk)
                rem -= len(chunk)
        os.replace(part_path, wav_path)
PYEOF
        then
            RIP_DIR="$OUT_CD"
        fi
    fi
fi
if [ -n "$RIP_DIR" ]; then
    GAME_ARGS="/cd+ $GAME_ARGS"
else
    GAME_ARGS="/cd- $GAME_ARGS"
fi

mkdir -p "$LOGS" "$SETTINGS"
CONF="$LOGS/pacman3k.conf"
rm -f "$LOGS"/pacman3k "$LOGS"/pacman3k.fifo "$LOGS"/pacman3k.memw "$LOGS"/pacman3k.render "$LOGS"/pacman3k.scene 2>/dev/null

# SU3000 / 2000E pod PC configuration: Pentium, 64 MB, Sound Blaster 16
cat > "$CONF" << EOF
[sdl]
output=opengl
[dosbox]
machine=svga_s3
memsize=64
[cpu]
core=normal
cputype=pentium
cycles=max
[sblaster]
sbtype=sb16
sbbase=220
irq=5
dma=1
hdma=5
[dos]
ems=false
umb=false
xms=true
[autoexec]
mount c "$DRIVEC"
mount f "$ROOT/emptycd" -t cdrom
c:
set dos4g=quiet
set vpctemp=c:\\vpctemp
set BLASTER=A220 I5 D1 H5 P330 T6
set SOUND=C:\\SB16
path c:\\dos;c:\\utils
cd \\pacman
pacman $GAME_ARGS > c:\\gameout.txt
exit
EOF

# ---- Pac-Man VR (1996 prototype / PACMAN3K) VPIX_* switches ----
export VPIX_PLAY=1
export VPIX_LOG="$LOGS/pacman3k"
export VPIX_HOOKS="$HOOKS"
export VPIX_SETTINGS="$SETTINGS/vpix_settings.txt"
export VPIX_CDSIG="$SIG"
export VPIX_FPS='50'
export VPIX_AIM_HEAD='0'
export VPIX_NOWALK='0'
export VPIX_WALK_TURN='0'
export VPIX_TRIG_WALK='0'
export VPIX_HUD_SCALE='1'
export VPIX_NOTURN='0'
export VPIX_WALKER='0'
export VPIX_SCREEN_CLIP='0'
export VPIX_SCREEN_H='240'
export VPIX_FLIC_PACE='0'
export VPIX_GLYPH_COLOUR='0'
export VPIX_SCARED_FACE='0'
export VPIX_FLIC_CENTRE='0'
export VPIX_MATERIALS='0'
export VPIX_SNOW='0'
export VPIX_HIDE_OWN_HEAD='0'
export VPIX_CROUCH='0'
export VPIX_HOLD_VIEW='0'
export VPIX_HAPTIC=''
export VPIX_ARM_TO_GUN='0'
export VPIX_TIMER_COPY='0'
export VPIX_NEAR_MODELS=''
export VPIX_ONE_SIDED=''
export VPIX_POLY_SELECT=''
export VPIX_MUZZLE=''
export VPIX_DUAL_GUN='0'
export VPIX_DUAL_GUN_MODEL=''
export VPIX_PICTURE_WAIT_MS='0'
export VPIX_PANEL_WORLD='0'
export VPIX_FREE_REF_LATCH='0'
export VPIX_FREE_YAW_MAX_DEG='0'
export VPIX_FULLPIC_LOCK='0'
export VPIX_SUB_LARGEST_FIRST='0'
export VPIX_FOLLOW_YAW='0'
export VPIX_CLAMP_Y=''
export VPIX_MOVE_Y=''
export VPIX_FOLLOW_LATCH='0'
export VPIX_FOLLOW_PITCH='0'
export VPIX_STICK_TWIST='0'
export VPIX_WORLD_SCALE=''
export VPIX_BLIT_NUDGE=''
export VPIX_ON_TOP=''
export VPIX_BLIT_PRIORITY='0'
export VPIX_BLIT_UNDER=''
export VPIX_HIDE_ABOVE=''
export VPIX_DEPTH_FIX='1'
export VPIX_PRIO_LAYERS='0'
export VPIX_BRIGHT_MODELS=''
export VPIX_LIGHT_WORLD='0'
export VPIX_PAL6='0'
export VPIX_SPRITE_CARD='0'
export VPIX_KEY_FRINGE='0'
export VPIX_SPRITE_TOP=''
export VPIX_SKY_SPRITE=''
export VPIX_PAD5_BLACK='0'
export VPIX_HIDE_DEATH_BOX='0'
export VPIX_JOYAXES='0'
export VPIX_TOP_BUTTONS='0'
export VPIX_DESK_CONVERGE='8000'
export VPIX_HAND_ROLL='0'
export VPIX_LEAN='0'
export VPIX_HEAD_CENTRE='0'
export VPIX_TWO_HANDS='0'
export VPIX_BOX_FORCEGLOVE='0'
export VPIX_BOX_GLOVE_TRACK='0'
export VPIX_MENU_FWD_FLIP='0'
export VPIX_BOX_RING_FEED='0'
export VPIX_DESK_BOX='0'
export VPIX_TRIM_LOCK='0'
export VPIX_BOX_KO_LIFT='0'
export VPIX_DECAL_STACK='0'
export VPIX_NO_AIM_ASSIST='0'
export VPIX_AIM_ASSIST_DEG='0'
export VPIX_AIM_ASSIST_FAR_DEG='0'
export VPIX_DESK_DOT='0'
export VPIX_THUMB_ON_B='0'
export VPIX_GUN_NUDGE='0'
export VPIX_AIM_MODES='0'
export VPIX_START_BITS='4'
export VPIX_BLIT3K_PRIO='0'
export VPIX_LTRIG_THUMB='0'
export VPIX_FOG3K='0'
export VPIX_MULTIVIEW3K='0'
export VPIX_DESK_ATTRACT_LOCK='1'
export VPIX_PICTURE_HEADLOCK='0'
export VPIX_PICTURE_BACK='0'
export VPIX_MMC='1'
export VPIX_ARM_POLL='1'
export VPIX_PIX3K='1'
export VPIX_SCREEN_W='320'
export VPIX_VIEW3K='4'
export VPIX_AERIAL3K='3'
export VPIX_SKY3K='0062C5'
export VPIX_RTT3K='5:10EE60:m'
export VPIX_COIN_STARTS='1'
export VPIX_CD_MAP='1:4,2:6'
if [ -n "$RIP_DIR" ]; then
    export VPIX_CD_DIR="$RIP_DIR"
else
    unset VPIX_CD_DIR
fi
unset VPIX_AERIAL3K_OFF VPIX_AIM_ASSIST_FAR VPIX_AIM_ASSIST_NEAR VPIX_BOX_KO_EXTRA VPIX_BOX_PUNCH_REL VPIX_BOX_SELECT_FEED VPIX_DECAL_BIAS VPIX_DECAL_GAP VPIX_GUN_SNAP_FAR VPIX_GUN_SNAP_NEAR VPIX_HAND_FWD_OFF VPIX_HAND_REACH_FIGHT VPIX_HAND_XY VPIX_HAND_X_SPREAD VPIX_HAND_Z VPIX_HAND_Z_RIGHT VPIX_HEAD_XY VPIX_MPEG_DIR VPIX_NATIVE

export VPIX_VR=0
export VPIX_VOICE=0
export VPIX_NET_LOCAL=1
export VPIX_VOICE_VOL_FILE="$SETTINGS/voice_pods.txt"

echo "Pac-Man VR (1996 prototype): $EXE"
echo "hooks                      : $HOOKS"
echo "config                     : $CONF"
echo "logs                       : $LOGS/pacman3k and $LOGS/pacman3k.render"
cd "$ROOT" && exec "$DOSBOX" -conf "$CONF" -nopromptfolder