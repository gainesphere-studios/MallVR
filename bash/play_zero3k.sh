#!/bin/bash
# MallVR - Zero Hour (ZERO3K, SU3000 / PIX2000E) launcher for Linux.
# Translates play.ps1 + games.ps1 for ZERO3K: locates ZERO/ZERO.EXE by SHA-1,
# writes logs/zero3k.conf, sets the VPIX_* environment variables, and runs DOSBox-X.
#
# Overridable: DOSBOX (default ./src/dosbox-x), GAMES (./games),
#              HOOKS (../hooks/ZERO3K.hooks), LOGS (./logs), SETTINGS (./settings)
set -u

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
DOSBOX="${DOSBOX:-$ROOT/src/dosbox-x}"
GAMES="${GAMES:-$ROOT/games}"
HOOKS="${HOOKS:-$ROOT/../hooks/ZERO3K.hooks}"
LOGS="${LOGS:-$ROOT/logs}"
SETTINGS="${SETTINGS:-$ROOT/settings}"
WANT_SHA1=53e799d472702bc3bca66f3cba1d0cb393f4d624

die() { echo "play_zero3k.sh: $*" >&2; exit 2; }
[ -x "$DOSBOX" ] || die "no DOSBox-X at $DOSBOX (build it first, or set DOSBOX=...)"
[ -r "$HOOKS" ]  || die "no hook table at $HOOKS (it is hooks/ZERO3K.hooks in the MallVR files; set HOOKS=...)"

# Locate <drive C root>/ZERO/ZERO.EXE, preferring the SHA-1 the hook table was built against
EXE=""; FALLBACK=""
while IFS= read -r f; do
    [ -n "$f" ] || continue
    [ -n "$FALLBACK" ] || FALLBACK="$f"
    if [ "$(sha1sum "$f" | cut -d' ' -f1)" = "$WANT_SHA1" ]; then EXE="$f"; break; fi
done < <(find "$GAMES" -type f -iname 'ZERO.EXE' -ipath '*/ZERO/ZERO.EXE' 2>/dev/null)
if [ -z "$EXE" ]; then
    [ -n "$FALLBACK" ] || die "ZERO/ZERO.EXE not found under $GAMES (the SU3000 HDD dump)"
    EXE="$FALLBACK"
    echo "warning: $EXE has SHA-1 $(sha1sum "$EXE" | cut -d' ' -f1), the hook table expects $WANT_SHA1 - the game may not render" >&2
fi
GAMEDIR="$(dirname "$EXE")"
DRIVEC="$(dirname "$GAMEDIR")"

# Empty CD-ROM drive F: (Zero Hour does not mount a CD image)
mkdir -p "$ROOT/emptycd"

# Disc-check signature: "CODE|NAME" from ZERO.INF if present
INF="$(find "$GAMEDIR" -maxdepth 1 -type f -iname 'ZERO.INF' | head -n1)"
SIG=""
if [ -n "$INF" ]; then
    C="$(tr -d '\r' < "$INF" | awk 'toupper($1)=="CODE"{ $1=""; sub(/^ +/,""); print; exit }')"
    N="$(tr -d '\r' < "$INF" | awk 'toupper($1)=="NAME"{ $1=""; sub(/^ +/,""); print; exit }')"
    SIG="$C|$N"
fi

mkdir -p "$LOGS" "$SETTINGS"
CONF="$LOGS/zero3k.conf"
rm -f "$LOGS"/zero3k "$LOGS"/zero3k.fifo "$LOGS"/zero3k.memw "$LOGS"/zero3k.render "$LOGS"/zero3k.scene 2>/dev/null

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
cd \\zero
zero > c:\\gameout.txt
exit
EOF

# ---- Zero Hour (ZERO3K) VPIX_* switches ----
export VPIX_PLAY=1
export VPIX_LOG="$LOGS/zero3k"
export VPIX_HOOKS="$HOOKS"
export VPIX_SETTINGS="$SETTINGS/vpix_settings.txt"
export VPIX_CDSIG="$SIG"
export VPIX_FPS='0'
export VPIX_AIM_HEAD='0'
export VPIX_NOWALK='0'
export VPIX_WALK_TURN='0'
export VPIX_TRIG_WALK='0'
export VPIX_HUD_SCALE='1'
export VPIX_NOTURN='0'
export VPIX_WALKER='0'
export VPIX_SCREEN_CLIP='0'
export VPIX_SCREEN_H='480'
export VPIX_FLIC_PACE='0'
export VPIX_GLYPH_COLOUR='0'
export VPIX_SCARED_FACE='0'
export VPIX_FLIC_CENTRE='0'
export VPIX_MATERIALS='0'
export VPIX_SNOW='0'
export VPIX_HIDE_OWN_HEAD='0'
export VPIX_CROUCH='0'
export VPIX_HOLD_VIEW='0'
export VPIX_HAPTIC='jackgun1=g:70:1,pistol=g:70:1,reload=r:40:0.5'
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
export VPIX_SUB_LARGEST_FIRST='1'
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
export VPIX_DECAL_STACK='1'
export VPIX_NO_AIM_ASSIST='0'
export VPIX_AIM_ASSIST_DEG='0'
export VPIX_AIM_ASSIST_FAR_DEG='0'
export VPIX_DESK_DOT='0'
export VPIX_THUMB_ON_B='0'
export VPIX_GUN_NUDGE='0'
export VPIX_AIM_MODES='0'
export VPIX_START_BITS='4'
export VPIX_BLIT3K_PRIO='1'
export VPIX_LTRIG_THUMB='1'
export VPIX_FOG3K='1'
export VPIX_MULTIVIEW3K='0'
export VPIX_DESK_ATTRACT_LOCK='1'
export VPIX_PICTURE_HEADLOCK='0'
export VPIX_PICTURE_BACK='0'
export VPIX_MMC='1'
export VPIX_ARM_POLL='1'
export VPIX_PIX3K='1'
export VPIX_SCREEN_W='640'
export VPIX_DECAL_GAP='5'
unset VPIX_AERIAL3K VPIX_AIM_ASSIST_FAR VPIX_AIM_ASSIST_NEAR VPIX_BOX_KO_EXTRA VPIX_BOX_PUNCH_REL VPIX_BOX_SELECT_FEED VPIX_CD_DIR VPIX_CD_MAP VPIX_COIN_STARTS VPIX_DECAL_BIAS VPIX_GUN_SNAP_FAR VPIX_GUN_SNAP_NEAR VPIX_HAND_FWD_OFF VPIX_HAND_REACH_FIGHT VPIX_HAND_XY VPIX_HAND_X_SPREAD VPIX_HAND_Z VPIX_HAND_Z_RIGHT VPIX_HEAD_XY VPIX_MPEG_DIR VPIX_NATIVE VPIX_RTT3K VPIX_SKY3K VPIX_VIEW3K

export VPIX_VR=0
export VPIX_VOICE=0
export VPIX_NET_LOCAL=1
export VPIX_VOICE_VOL_FILE="$SETTINGS/voice_pods.txt"

echo "Zero Hour: $EXE"
echo "hooks    : $HOOKS"
echo "config   : $CONF"
echo "logs     : $LOGS/zero3k and $LOGS/zero3k.render"
cd "$ROOT" && exec "$DOSBOX" -conf "$CONF" -nopromptfolder