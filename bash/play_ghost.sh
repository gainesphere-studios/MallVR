#!/bin/bash
# MallVR - Ghost Train (SU2000) launcher for Linux.
# Translates play.ps1 + games.ps1 for GHOST: locates GHOST/GHOST.EXE by SHA-1,
# writes logs/ghost.conf, sets the VPIX_* environment variables, and runs DOSBox-X.
#
# Overridable: DOSBOX (default ./src/dosbox-x), GAMES (./games),
#              HOOKS (../hooks/GHOST.hooks), LOGS (./logs), SETTINGS (./settings)
set -u

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
DOSBOX="${DOSBOX:-$ROOT/src/dosbox-x}"
GAMES="${GAMES:-$ROOT/games}"
HOOKS="${HOOKS:-$ROOT/../hooks/GHOST.hooks}"
LOGS="${LOGS:-$ROOT/logs}"
SETTINGS="${SETTINGS:-$ROOT/settings}"
WANT_SHA1=ce0a36969d418cd591c0e7f32f9e3a35c6748adc      # GHOST.EXE in Simon's SU2000 HDD dump
                                                        # (Ghost Train v01.00.11 / GHOST11 has a different SHA-1)

die() { echo "play_ghost_train.sh: $*" >&2; exit 2; }
[ -x "$DOSBOX" ] || die "no DOSBox-X at $DOSBOX (build it first, or set DOSBOX=...)"
[ -r "$HOOKS" ]  || die "no hook table at $HOOKS (it is hooks/GHOST.hooks in the MallVR files; set HOOKS=...)"

# Locate <drive C root>/GHOST/GHOST.EXE, preferring the SHA-1 the hook table was built against
EXE=""; FALLBACK=""
while IFS= read -r f; do
    [ -n "$f" ] || continue
    [ -n "$FALLBACK" ] || FALLBACK="$f"
    if [ "$(sha1sum "$f" | cut -d' ' -f1)" = "$WANT_SHA1" ]; then EXE="$f"; break; fi
done < <(find "$GAMES" -type f -iname 'GHOST.EXE' -ipath '*/GHOST/GHOST.EXE' 2>/dev/null)
if [ -z "$EXE" ]; then
    [ -n "$FALLBACK" ] || die "GHOST/GHOST.EXE not found under $GAMES (the SU2000 HDD dump)"
    EXE="$FALLBACK"
    echo "warning: $EXE has SHA-1 $(sha1sum "$EXE" | cut -d' ' -f1), the hook table expects $WANT_SHA1 - the game may not render" >&2
fi
GAMEDIR="$(dirname "$EXE")"
DRIVEC="$(dirname "$GAMEDIR")"

# Empty CD-ROM drive F: (Ghost Train does not use a CD image)
mkdir -p "$ROOT/emptycd"

# Disc-check signature: "CODE|NAME" from GHOST.INF
INF="$(find "$GAMEDIR" -maxdepth 1 -type f -iname 'GHOST.INF' | head -n1)"
SIG=""
if [ -n "$INF" ]; then
    C="$(tr -d '\r' < "$INF" | awk 'toupper($1)=="CODE"{ $1=""; sub(/^ +/,""); print; exit }')"
    N="$(tr -d '\r' < "$INF" | awk 'toupper($1)=="NAME"{ $1=""; sub(/^ +/,""); print; exit }')"
    SIG="$C|$N"
fi

mkdir -p "$LOGS" "$SETTINGS"
CONF="$LOGS/ghost.conf"
rm -f "$LOGS"/ghost "$LOGS"/ghost.fifo "$LOGS"/ghost.memw "$LOGS"/ghost.render "$LOGS"/ghost.scene 2>/dev/null

cat > "$CONF" << EOF
[sdl]
output=opengl
[dosbox]
machine=svga_s3
memsize=32
[cpu]
core=normal
cputype=486
cycles=max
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
path c:\\dos;c:\\utils
cd \\ghost
ghost /c1 /vcc > c:\\gameout.txt
exit
EOF

# ---- Ghost Train (GHOST) VPIX_* switches ----
export VPIX_PLAY=1
export VPIX_LOG="$LOGS/ghost"
export VPIX_HOOKS="$HOOKS"
export VPIX_SETTINGS="$SETTINGS/vpix_settings.txt"
export VPIX_CDSIG="$SIG"
export VPIX_FPS='0'
export VPIX_AIM_HEAD='0'
export VPIX_NOWALK='1'
export VPIX_WALK_TURN='0'
export VPIX_TRIG_WALK='0'
export VPIX_HUD_SCALE='1'
export VPIX_NOTURN='1'
export VPIX_WALKER='0'
export VPIX_SCREEN_CLIP='268'
export VPIX_SCREEN_H='248'
export VPIX_FLIC_PACE='0'
export VPIX_GLYPH_COLOUR='1'
export VPIX_SCARED_FACE='0'
export VPIX_FLIC_CENTRE='0'
export VPIX_MATERIALS='0'
export VPIX_SNOW='0'
export VPIX_HIDE_OWN_HEAD='0'
export VPIX_CROUCH='0'
export VPIX_HOLD_VIEW='0'
export VPIX_HAPTIC='gun0=g:50:0.8,fire.wav=g:50:0.8,ouch=b:160:1,bodhit=b:120:0.9'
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
export VPIX_DEPTH_FIX='0'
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
export VPIX_JOYAXES='1'
export VPIX_TOP_BUTTONS='1'
export VPIX_DESK_CONVERGE='4000'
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
export VPIX_START_BITS='0'
export VPIX_BLIT3K_PRIO='0'
export VPIX_LTRIG_THUMB='0'
export VPIX_FOG3K='0'
export VPIX_MULTIVIEW3K='0'
export VPIX_DESK_ATTRACT_LOCK='0'
export VPIX_PICTURE_HEADLOCK='0'
export VPIX_PICTURE_BACK='0'
unset VPIX_AERIAL3K VPIX_AIM_ASSIST_FAR VPIX_AIM_ASSIST_NEAR VPIX_ARM_POLL VPIX_BOX_KO_EXTRA VPIX_BOX_PUNCH_REL VPIX_BOX_SELECT_FEED VPIX_CD_DIR VPIX_CD_MAP VPIX_COIN_STARTS VPIX_DECAL_BIAS VPIX_DECAL_GAP VPIX_GUN_SNAP_FAR VPIX_GUN_SNAP_NEAR VPIX_HAND_FWD_OFF VPIX_HAND_REACH_FIGHT VPIX_HAND_XY VPIX_HAND_X_SPREAD VPIX_HAND_Z VPIX_HAND_Z_RIGHT VPIX_HEAD_XY VPIX_MMC VPIX_MPEG_DIR VPIX_NATIVE VPIX_PIX3K VPIX_RTT3K VPIX_SCREEN_W VPIX_SKY3K VPIX_VIEW3K

export VPIX_VR=0
export VPIX_VOICE=0
export VPIX_NET_LOCAL=1
export VPIX_VOICE_VOL_FILE="$SETTINGS/voice_pods.txt"

echo "Ghost Train: $EXE"
echo "hooks      : $HOOKS"
echo "config     : $CONF"
echo "logs       : $LOGS/ghost and $LOGS/ghost.render"
cd "$ROOT" && exec "$DOSBOX" -conf "$CONF" -nopromptfolder