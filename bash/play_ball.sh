#!/bin/bash
# MallVR - Buggy Ball launcher for Linux: solo (the computer drives the other cars), window or side-by-side stereo.
# Buggy Ball is a native rebuild: no DOS program runs, the MallVR engine plays the game from its data folder (BALL, the one
# holding RUNFILES\CARS.DBS). DOSBox-X is only the host. A hand translation of what the Windows launcher does for this game.
#
# Put this file in the "dosbox-x" folder (the one with src/ and games/) and run:   ./play_ball.sh
# Side-by-side stereo for your headset:   VPIX_SBS=full ./play_ball.sh     (or half)
#   VPIX_SBS_MONITOR=2 picks the 2nd display; VPIX_WIN_W / VPIX_WIN_H set the window size.
# Window controls (docs/CONTROLS.txt): turbo = Space or right mouse button.
# Overridable: DOSBOX (default ./src/dosbox-x), GAMES (./games), MUSIC (./music)
# Music: WAV files in ./music/buggy play as the game's music (the original CD audio is not available); none = silent.
# Requires the Linux file-path fix in vpix_buggy.h (the game asks for its files with backslashes, in any letter case).
# Not covered: linked games (up to 4 players).
set -u
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
DOSBOX="${DOSBOX:-$ROOT/src/dosbox-x}"
GAMES="${GAMES:-$ROOT/games}"
MUSIC="${MUSIC:-$ROOT/music}"
LOGS="${LOGS:-$ROOT/logs}"
SETTINGS="${SETTINGS:-$ROOT/settings}"

die() { echo "play_ball.sh: $*" >&2; exit 2; }
[ -x "$DOSBOX" ] || die "no DOSBox-X at $DOSBOX (build it first, or set DOSBOX=...)"

# the game's data folder: a folder called BALL that holds RUNFILES/CARS.DBS
DATADIR=""
while IFS= read -r d; do
    if [ -n "$(find "$d" -maxdepth 2 -type f -iname 'CARS.DBS' -ipath '*/RUNFILES/CARS.DBS' 2>/dev/null | head -n1)" ]; then DATADIR="$d"; break; fi
done < <(find "$GAMES" -type d -iname 'BALL' 2>/dev/null)
[ -n "$DATADIR" ] || die "Buggy Ball not found: put its BALL folder (the one holding RUNFILES/CARS.DBS) inside $GAMES"

mkdir -p "$LOGS" "$SETTINGS" "$MUSIC/buggy"
CONF="$LOGS/ball.conf"
rm -f "$LOGS"/ball "$LOGS"/ball.buggy "$LOGS"/ball.render "$LOGS"/ball.calls "$LOGS"/ball.pace "$LOGS"/ball.scene 2>/dev/null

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

# ---- the game's switches (play.ps1 sets exactly these for Buggy Ball; everything else is the launcher's default) ----
export VPIX_PLAY=1
export VPIX_LOG="$LOGS/ball"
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
export VPIX_FLIC_CENTRE='1'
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
unset VPIX_HOOKS VPIX_CDSIG       # a native game has no hook table and no disc check
export VPIX_VR=0                       # no headset runtime on Linux: window / side-by-side mode
export VPIX_VOICE=0                    # voice chat is only for linked games
export VPIX_NET_LOCAL=1
export VPIX_VOICE_VOL_FILE="$SETTINGS/voice_pods.txt"
export VPIX_NATIVE=buggy
export VPIX_BUGGY_DIR="$DATADIR"
export VPIX_MUSIC_DIR="$MUSIC"                      # engine music for the rebuilds (<native>.mp3); Buggy Ball has none unless you add buggy.mp3
export VPIX_BUGGY_MUSIC="$MUSIC/buggy"              # WAVs dropped here play as the game music
# ball badges (Gainesphere / MallVR): used when engine/buggy/ball_logo_256.rgba (+ ball_logo2_256.rgba) exists next to the MallVR files
LOGO=""
for d in "$ROOT/buggy" "$ROOT/../buggy" "$ROOT/../engine/buggy"; do [ -r "$d/ball_logo_256.rgba" ] && { LOGO="$d/ball_logo_256.rgba"; break; }; done
export VPIX_BUGGY_LOGO="${LOGO:-none}"              # none = plain ball
# VPIX_SBS / VPIX_SBS_MONITOR / VPIX_WIN_W / VPIX_WIN_H come from your environment as they are

echo "Buggy Ball: $DATADIR"
echo "music     : $MUSIC/buggy (WAV files)"
echo "ball logo : ${LOGO:-none (plain ball)}"
echo "config    : $CONF"
echo "logs      : $LOGS/ball, $LOGS/ball.buggy and $LOGS/ball.render"
cd "$ROOT" && exec "$DOSBOX" -conf "$CONF" -nopromptfolder
