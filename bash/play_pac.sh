#!/bin/bash
# MallVR - Pac-Man VR (the SU2000 release, "PAC") launcher for Linux.
# A hand translation of what the Windows launcher (play.ps1 + games.ps1) does for this one game:
# finds the game and its CD image, writes a DOSBox-X config, sets the game's VPIX_* switches, starts DOSBox-X.
#
# Put this file in the "dosbox-x" folder (the one with src/ and games/) and run:   ./play_pac.sh
# Window / side-by-side stereo for your headset:   VPIX_SBS=full ./play_pac.sh     (or half; VPIX_SBS_MONITOR=2 picks the 2nd display)
# Overridable: DOSBOX (default ./src/dosbox-x), GAMES (./games), HOOKS (../hooks/PAC.hooks)
set -u
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
DOSBOX="${DOSBOX:-$ROOT/src/dosbox-x}"
GAMES="${GAMES:-$ROOT/games}"
HOOKS="${HOOKS:-$ROOT/../hooks/PAC.hooks}"
LOGS="${LOGS:-$ROOT/logs}"
SETTINGS="${SETTINGS:-$ROOT/settings}"
WANT_SHA1=8122b1e2c672363f6b0798d8af0a4b57e715199b      # the PAC.EXE the hook table was built against (Simon's SU2000 HDD dump)

die() { echo "play_pac.sh: $*" >&2; exit 2; }
[ -x "$DOSBOX" ] || die "no DOSBox-X at $DOSBOX (build it first, or set DOSBOX=...)"
[ -r "$HOOKS" ]  || die "no hook table at $HOOKS (it is hooks/PAC.hooks in the MallVR files; set HOOKS=...)"

# the game: <drive C root>/PAC/PAC.EXE
EXE="$(find "$GAMES" -type f -iname 'PAC.EXE' -ipath '*/PAC/PAC.EXE' 2>/dev/null | head -n1)"
[ -n "$EXE" ] || die "PAC/PAC.EXE not found under $GAMES (the SU2000 HDD dump)"
GAMEDIR="$(dirname "$EXE")"
DRIVEC="$(dirname "$GAMEDIR")"                          # the dump root: PAC/, DOS/, UTILS/ ...
GOT="$(sha1sum "$EXE" | cut -d' ' -f1)"
[ "$GOT" = "$WANT_SHA1" ] || echo "warning: PAC.EXE is $GOT, the hook table expects $WANT_SHA1 - the game may not render" >&2

# CD-ROM drive F: the game's disc image
CUE="$(find "$GAMES" -type f -iname 'PACMAN.CUE' 2>/dev/null | head -n1)"
[ -n "$CUE" ] || die "PACMAN.CUE (+ PACMAN.BIN) not found under $GAMES"

# disc-check signature: "CODE|NAME" from PAC.INF
INF="$(find "$GAMEDIR" -maxdepth 1 -type f -iname 'PAC.INF' | head -n1)"
SIG=""
if [ -n "$INF" ]; then
    C="$(tr -d '\r' < "$INF" | awk 'toupper($1)=="CODE"{ $1=""; sub(/^ +/,""); print; exit }')"
    N="$(tr -d '\r' < "$INF" | awk 'toupper($1)=="NAME"{ $1=""; sub(/^ +/,""); print; exit }')"
    SIG="$C|$N"
fi

mkdir -p "$LOGS" "$SETTINGS"
CONF="$LOGS/pac.conf"
rm -f "$LOGS"/pac.fifo "$LOGS"/pac.memw "$LOGS"/pac.render "$LOGS"/pac.scene 2>/dev/null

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
imgmount f "$CUE" -t cdrom
c:
set dos4g=quiet
set vpctemp=c:\\vpctemp
path c:\\dos;c:\\utils
cd \\pac
pac /vcc /solo > c:\\gameout.txt
exit
EOF

# ---- the game's switches (play.ps1 sets exactly these for PAC; everything else is the launcher's default) ----
export VPIX_PLAY=1
export VPIX_LOG="$LOGS/pac"
export VPIX_HOOKS="$HOOKS"
export VPIX_SETTINGS="$SETTINGS/vpix_settings.txt"
export VPIX_CDSIG="$SIG"
export VPIX_FPS=0
export VPIX_AIM_HEAD='0'
export VPIX_NOWALK='0'
export VPIX_WALK_TURN='1'
export VPIX_TRIG_WALK='1'
export VPIX_HUD_SCALE='0.8'
export VPIX_NOTURN='0'
export VPIX_WALKER='0'
export VPIX_SCREEN_CLIP='0'
export VPIX_SCREEN_H='0'
export VPIX_FLIC_PACE='0'
export VPIX_GLYPH_COLOUR='0'
export VPIX_SCARED_FACE='1'
export VPIX_FLIC_CENTRE='1'
export VPIX_MATERIALS='1'
export VPIX_SNOW='0'
export VPIX_HIDE_OWN_HEAD='0'
export VPIX_CROUCH='0'
export VPIX_HOLD_VIEW='0'
export VPIX_HAPTIC='death.wav=b:400:1'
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
export VPIX_BLIT_UNDER='bells'
export VPIX_HIDE_ABOVE=''
export VPIX_DEPTH_FIX='1'
export VPIX_PRIO_LAYERS='0'
export VPIX_BRIGHT_MODELS='floor.bin,penflr,ghost\blinky,ghost\inky,ghost\pinky,ghost\clyde,ghost\blue,ghost\white'
export VPIX_LIGHT_WORLD='1'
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
export VPIX_START_BITS='0'
export VPIX_BLIT3K_PRIO='0'
export VPIX_LTRIG_THUMB='0'
export VPIX_FOG3K='0'
export VPIX_MULTIVIEW3K='0'
export VPIX_DESK_ATTRACT_LOCK='0'
export VPIX_PICTURE_HEADLOCK='0'
export VPIX_PICTURE_BACK='0'
unset VPIX_AERIAL3K VPIX_AIM_ASSIST_FAR VPIX_AIM_ASSIST_NEAR VPIX_ARM_POLL VPIX_BOX_KO_EXTRA VPIX_BOX_PUNCH_REL VPIX_BOX_SELECT_FEED VPIX_CD_DIR VPIX_CD_MAP VPIX_COIN_STARTS VPIX_DECAL_BIAS VPIX_DECAL_GAP VPIX_GUN_SNAP_FAR VPIX_GUN_SNAP_NEAR VPIX_HAND_FWD_OFF VPIX_HAND_REACH_FIGHT VPIX_HAND_XY VPIX_HAND_X_SPREAD VPIX_HAND_Z VPIX_HAND_Z_RIGHT VPIX_HEAD_XY VPIX_MMC VPIX_MPEG_DIR VPIX_NATIVE VPIX_PIX3K VPIX_RTT3K VPIX_SCREEN_W VPIX_SKY3K VPIX_VIEW3K
export VPIX_VR=0                       # no headset runtime on Linux: window / side-by-side mode
export VPIX_VOICE=0                    # voice chat only in linked games
export VPIX_NET_LOCAL=1
export VPIX_VOICE_VOL_FILE="$SETTINGS/voice_pods.txt"
# VPIX_SBS / VPIX_SBS_MONITOR / VPIX_WIN_W / VPIX_WIN_H are taken from your environment as they are

echo "Pac-Man VR: $EXE"
echo "CD image  : $CUE"
echo "config    : $CONF"
echo "logs      : $LOGS/pac and $LOGS/pac.render"
cd "$ROOT" && exec "$DOSBOX" -conf "$CONF" -nopromptfolder
