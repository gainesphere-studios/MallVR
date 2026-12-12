#!/bin/bash
# MallVR - VTOL launcher for Linux: solo (the computer flies the enemy jets), window or side-by-side stereo.
# VTOL (Virtuality 1000SD, 1991) is a "lost game": no copy of its software survives, so the MallVR author rebuilt it from footage and press.
# Nothing of it is read from your games folder: the MallVR engine plays it by itself and DOSBox-X is only the host. A hand translation of what
# the Windows launcher does for this game.
#
# Put this file in the "dosbox-x" folder (the one with src/) and run:   ./play_vtol.sh
# Side-by-side stereo for your headset:   VPIX_SBS=full ./play_vtol.sh     (or half)
#   VPIX_SBS_MONITOR=2 picks the 2nd display; VPIX_WIN_W / VPIX_WIN_H set the window size.
# THE FIRST SCREEN MAY BE BLACK: that is the title card, a picture that is not shipped. Click in the game window, or press Space, to go on to the
#   menu. There A / D (or the stick) pick the page: CADET, PILOT, ACE, PILOT VS PILOT; Space or a click = PLAY. The red marks count down about 2 a
#   second and the round starts by itself when they run out.
# Window controls: mouse look round the cockpit, W / S nose down / up, A / D roll, Shift / Ctrl more / less power, Q / E sideways correction,
#   Space or left mouse button = cannon, F = missile (when the sight has a target), Tab = afterburner (Ace). Hover, take off straight up, then fly.
# Music: none of the game's tunes is known; if you have a tune, put vtol.mp3 in ./music.
# Overridable: DOSBOX (default ./src/dosbox-x), MUSIC (./music). Tuning knobs (VTOL_SKILL=0-3, VTOL_TIME, VTOL_WAVES, VTOL_ENEMIES, VTOL_SPEED,
# VTOL_LANDASSIST ...) are read from your environment: see the comment at the top of vpix_1k_vtol.h.
# Requires the keyboard fix in vpix_1k_vtol.h (all the window keys are read through a Windows-only branch in the original).
# Not covered: linked games (up to 4 players).
set -u
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
DOSBOX="${DOSBOX:-$ROOT/src/dosbox-x}"
MUSIC="${MUSIC:-$ROOT/music}"
LOGS="${LOGS:-$ROOT/logs}"
SETTINGS="${SETTINGS:-$ROOT/settings}"

die() { echo "play_vtol.sh: $*" >&2; exit 2; }
[ -x "$DOSBOX" ] || die "no DOSBox-X at $DOSBOX (build it first, or set DOSBOX=...)"

mkdir -p "$LOGS" "$SETTINGS" "$MUSIC"
CONF="$LOGS/vtol.conf"
rm -f "$LOGS"/vtol "$LOGS"/vtol.vtol "$LOGS"/vtol.render "$LOGS"/vtol.calls "$LOGS"/vtol.pace "$LOGS"/vtol.scene 2>/dev/null

cat > "$CONF" << EOF
[sdl]
output=opengl
[dosbox]
machine=svga_s3
memsize=16
[cpu]
cycles=3000
[autoexec]
EOF

# ---- the game's switches (play.ps1 sets exactly these for VTOL; everything else is the launcher's default) ----
export VPIX_PLAY=1
export VPIX_LOG="$LOGS/vtol"
export VPIX_SETTINGS="$SETTINGS/vpix_settings.txt"
export VPIX_FPS=0
export VPIX_AIM_HEAD='0'
export VPIX_NOWALK='0'
export VPIX_WALK_TURN='0'
export VPIX_TRIG_WALK='0'
export VPIX_HUD_SCALE='1'
export VPIX_NOTURN='0'
export VPIX_WALKER='0'
export VPIX_SCREEN_CLIP='0'
export VPIX_SCREEN_H='0'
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
export VPIX_PICTURE_HEADLOCK='0'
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
export VPIX_PICTURE_BACK='0'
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
export VPIX_JOYAXES='1'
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
unset VPIX_AERIAL3K VPIX_AIM_ASSIST_FAR VPIX_AIM_ASSIST_NEAR VPIX_ARM_POLL VPIX_BOX_KO_EXTRA VPIX_BOX_PUNCH_REL VPIX_BOX_SELECT_FEED VPIX_CD_DIR VPIX_CD_MAP VPIX_COIN_STARTS VPIX_DECAL_BIAS VPIX_DECAL_GAP VPIX_GUN_SNAP_FAR VPIX_GUN_SNAP_NEAR VPIX_HAND_FWD_OFF VPIX_HAND_REACH_FIGHT VPIX_HAND_XY VPIX_HAND_X_SPREAD VPIX_HAND_Z VPIX_HAND_Z_RIGHT VPIX_HEAD_XY VPIX_MMC VPIX_MPEG_DIR VPIX_NATIVE VPIX_PIX3K VPIX_RTT3K VPIX_SCREEN_W VPIX_SKY3K VPIX_VIEW3K
unset VPIX_HOOKS VPIX_CDSIG       # a rebuilt game has no hook table and no disc check
export VPIX_VR=0                       # no headset runtime on Linux: window / side-by-side mode
export VPIX_VOICE=0                    # voice chat is only for linked games
export VPIX_NET_LOCAL=1
export VPIX_VOICE_VOL_FILE="$SETTINGS/voice_pods.txt"
export VPIX_NATIVE=vtol
export VPIX_MUSIC_DIR="$MUSIC"          # <native>.mp3 here = the game's music
# VPIX_SBS / VPIX_SBS_MONITOR / VPIX_WIN_W / VPIX_WIN_H come from your environment as they are

echo "VTOL (rebuilt by the MallVR author; no game files needed)"
echo "music     : $MUSIC/vtol.mp3 $( [ -r "$MUSIC/vtol.mp3" ] && echo '(found)' || echo '(not there: silent)' )"
echo "config    : $CONF"
echo "logs      : $LOGS/vtol, $LOGS/vtol.vtol and $LOGS/vtol.render"
echo "(a black first screen is the title card: click in the game window or press Space)"
cd "$ROOT" && exec "$DOSBOX" -conf "$CONF" -nopromptfolder
