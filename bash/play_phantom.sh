#!/bin/bash
# MallVR - Phantom Freight (Halloween 2026; a Ghost Train mod) launcher for Linux: solo, window or side-by-side stereo.
# A hand translation of what the Windows launcher (play.ps1 + games.ps1 + phantom_env.ps1) does for this one game: it runs Ghost Train
# (from the SU2000 HDD dump) on its own writable layer, makes the changed game files from YOUR Ghost Train files (phantom_mod.sh),
# and sets the ride's switches.
#
# Put this file AND phantom_mod.sh in the "dosbox-x" folder (the one with src/ and games/), and the three folders phantom_assets,
# phantom_monsters and phantom_ride in dosbox-x/engine/ (the folder the Windows version calls "engine"), then run:   ./play_phantom.sh
# Side-by-side stereo for your headset:   VPIX_SBS=full ./play_phantom.sh     (or half)
#   VPIX_SBS_MONITOR=2 picks the 2nd display; VPIX_WIN_W / VPIX_WIN_H set the window size.
# Overridable: DOSBOX (default ./src/dosbox-x), GAMES (./games), ENG (./engine), HOOKS (../hooks/GHOST.hooks)
# Needs ffmpeg (the intro video and some sounds): sudo apt install ffmpeg
# Optional, found by themselves under games/: Dactyl Nightmare's OBJECTS/DACTYL.BIN (the Dactyl that snatches slow riders), HUMAN.BIN next to
# it (the museum's visitor) and Zone Hunter's KICKW/GUN.BIN (the dual-gun model; without it the ride uses Ghost Train's own gun).
# Not covered: linked pods.
set -u
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
DOSBOX="${DOSBOX:-$ROOT/src/dosbox-x}"
GAMES="${GAMES:-$ROOT/games}"
ENG="${ENG:-$ROOT/engine}"
HOOKS="${HOOKS:-$ROOT/../hooks/GHOST.hooks}"
LOGS="${LOGS:-$ROOT/logs}"
SETTINGS="${SETTINGS:-$ROOT/settings}"
WANT_SHA1=ce0a36969d418cd591c0e7f32f9e3a35c6748adc      # the GHOST.EXE (Ghost Train) the hook table was built against

die() { echo "play_phantom.sh: $*" >&2; exit 2; }
[ -x "$DOSBOX" ] || die "no DOSBox-X at $DOSBOX (build it first, or set DOSBOX=...)"
[ -r "$HOOKS" ]  || die "no hook table at $HOOKS (it is hooks/GHOST.hooks in the MallVR files; set HOOKS=...)"
[ -r "$ROOT/phantom_mod.sh" ] || die "phantom_mod.sh must sit next to this script"
RIDE="$ENG/phantom_ride"
for d in phantom_ride phantom_monsters phantom_assets; do [ -d "$ENG/$d" ] || die "missing $ENG/$d: copy the folders phantom_assets, phantom_monsters and phantom_ride into $ENG"; done
command -v ffmpeg >/dev/null || echo "warning: ffmpeg not found - the intro video and some sounds will not play (sudo apt install ffmpeg)" >&2

# Ghost Train: <drive C root>/GHOST/GHOST.EXE, picked by SHA-1
EXE=""; FALLBACK=""
while IFS= read -r f; do
    [ -n "$f" ] || continue
    [ -n "$FALLBACK" ] || FALLBACK="$f"
    if [ "$(sha1sum "$f" | cut -d' ' -f1)" = "$WANT_SHA1" ]; then EXE="$f"; break; fi
done < <(find "$GAMES" -type f -iname 'GHOST.EXE' -ipath '*/GHOST/GHOST.EXE' 2>/dev/null)
if [ -z "$EXE" ]; then
    [ -n "$FALLBACK" ] || die "Ghost Train (GHOST/GHOST.EXE) not found under $GAMES (the SU2000 HDD dump)"
    EXE="$FALLBACK"
    echo "warning: no GHOST.EXE with SHA-1 $WANT_SHA1 found; using $EXE ($(sha1sum "$EXE" | cut -d' ' -f1)) - the game may not render" >&2
fi
GAMEDIR="$(dirname "$EXE")"
DRIVEC="$(dirname "$GAMEDIR")"                          # the dump root: GHOST/, DOS/, UTILS/ ...
[ -n "$(find "$DRIVEC" -maxdepth 2 -type f -iname 'DOS4GW.EXE' -ipath '*/UTILS/*' 2>/dev/null | head -n1)" ] ||
    echo "warning: no UTILS/DOS4GW.EXE under $DRIVEC - the DOS extender is missing, the game will not start" >&2
SRC="$(find "$GAMEDIR" -maxdepth 1 -type d -iname 'RUNFILES' | head -n1)"
[ -n "$SRC" ] || die "no RUNFILES folder in $GAMEDIR"

# the game's own writable layer over C: (its scores and settings never touch your Ghost Train files)
OV="$SETTINGS/phantom"
mkdir -p "$OV" "$LOGS" "$ROOT/emptycd"
[ -d "$ENG/mods/phantom" ] && cp -r "$ENG/mods/phantom/." "$OV/"
# the changed game files, made from your own Ghost Train files
bash "$ROOT/phantom_mod.sh" --src "$SRC" --dst "$OV/GHOST/RUNFILES" --monsters "$ENG/phantom_monsters" --assets "$ENG/phantom_assets" > "$LOGS/phantom_mod.log" 2>&1 ||
    { cat "$LOGS/phantom_mod.log" >&2; die "Phantom Freight could not be set up from your Ghost Train files (see above)"; }

# disc-check signature: "CODE|NAME" from GHOST.INF
SIG=""
INF="$(find "$GAMEDIR" -maxdepth 1 -type f -iname 'GHOST.INF' | head -n1)"
if [ -n "$INF" ]; then
    C="$(tr -d '\r' < "$INF" | awk 'toupper($1)=="CODE"{ $1=""; sub(/^ +/,""); print; exit }')"
    N="$(tr -d '\r' < "$INF" | awk 'toupper($1)=="NAME"{ $1=""; sub(/^ +/,""); print; exit }')"
    SIG="$C|$N"
fi

mkdir -p "$SETTINGS"
CONF="$LOGS/phantom.conf"
rm -f "$LOGS"/phantom "$LOGS"/phantom.fifo "$LOGS"/phantom.memw "$LOGS"/phantom.render "$LOGS"/phantom.scene 2>/dev/null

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
mount -t overlay c "$OV"
mount f "$ROOT/emptycd" -t cdrom
c:
set dos4g=quiet
set vpctemp=c:\\vpctemp
path c:\\dos;c:\\utils
cd \\ghost
ghost /c1 /vcc > c:\\gameout.txt
exit
EOF

# ---- the game's switches (play.ps1 sets exactly these for Phantom Freight; everything else is the launcher's default) ----
export VPIX_PLAY=1
export VPIX_LOG="$LOGS/phantom"
export VPIX_HOOKS="$HOOKS"
export VPIX_SETTINGS="$SETTINGS/vpix_settings.txt"
export VPIX_CDSIG="$SIG"
export VPIX_FPS=0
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
export VPIX_DUAL_GUN='10'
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
unset VPIX_AERIAL3K VPIX_AIM_ASSIST_FAR VPIX_AIM_ASSIST_NEAR VPIX_ARM_POLL VPIX_BOX_KO_EXTRA VPIX_BOX_PUNCH_REL VPIX_BOX_SELECT_FEED VPIX_CD_DIR VPIX_CD_MAP VPIX_COIN_STARTS VPIX_DECAL_BIAS VPIX_DECAL_GAP VPIX_GUN_SNAP_FAR VPIX_GUN_SNAP_NEAR VPIX_HAND_FWD_OFF VPIX_HAND_REACH_FIGHT VPIX_HAND_XY VPIX_HAND_X_SPREAD VPIX_HAND_Z VPIX_HAND_Z_RIGHT VPIX_HEAD_XY VPIX_MMC VPIX_MPEG_DIR VPIX_NATIVE VPIX_PIX3K VPIX_RTT3K VPIX_SCREEN_W VPIX_SKY3K VPIX_VIEW3K

# the gun in each hand: Zone Hunter's gun (it has a muzzle flash) if you have Zone Hunter, else Ghost Train's own
ZG=""
while IFS= read -r f; do
    [ "$(basename "$(dirname "$f")" | tr 'a-z' 'A-Z')" = "KICKW" ] && { ZG="$f"; break; }
done < <(find "$GAMES" -type f -iname 'GUN.BIN' 2>/dev/null)
if [ -z "$ZG" ]; then ZG="$(find "$GAMEDIR" -ipath '*/MODELS/CART/GUN.BIN' -type f 2>/dev/null | head -n1)"; fi
[ -n "$ZG" ] && export VPIX_DUAL_GUN_MODEL="$ZG"

# the ride's switches (phantom_env.ps1): {RIDE} = ENG/phantom_ride, {ENG} = ENG, {OV} = the game's layer
export VPIX_SKY_FLYERS="$RIDE/sky"
export VPIX_SNATCH_WITCH="1"
export VPIX_DECOR="$RIDE/decor/MODELS/PFDECOR"
export VPIX_TITLE3D="$RIDE/title3d"
export VPIX_THANKS="$RIDE/thanks"
export VPIX_GHOST_SETS="$RIDE/monsters/patch;$ENG/phantom_monsters/floaty_head;$ENG/phantom_monsters/swamp_demon;$ENG/phantom_monsters/grey_alien;$ENG/phantom_monsters/hooded_mask"
export VPIX_GHOST_TRAIN="0"
export VPIX_GHOST_BIG="1.6"
export VPIX_FOG="1500,16000,38,42,48"
export VPIX_SMOKE="24"
export VPIX_SPOOKY_LIGHT="1"
export VPIX_TARGETS="26"
export VPIX_PUMPKINS="1"
export VPIX_GRIME="1"
export VPIX_PROPS="$RIDE/kenney_bin"
export VPIX_COASTER_FX="1"
export VPIX_HUD_STEREO="1.5"
export VPIX_JUMP="900"
export VPIX_OVERLAY="$OV"
export VPIX_DUAL_GUN_POSE="0,0.55,0,0,-20"
export VPIX_STAGE_TIME="40"
export VPIX_FLOOR_STAGES="0,1,2,3,4,5,6,7"
export VPIX_NO_CLOCK="1"
export VPIX_RIDE_MUSIC="$RIDE/music/phantom_techno.mp3|128;$RIDE/music/gs-song-merry-eerie.mp3|138;$RIDE/music/synthdread.wav|89.5"
unset VPIX_END_MUSIC
export VPIX_ATTRACT_MUSIC="$RIDE/music/ride2_hell_take1.mp3"
export VPIX_SKIP_INITIALS="1"
export VPIX_SWORD="2600"
export VPIX_AIM_RING="0"
export VPIX_LTRIG_MOVE="1"
export VPIX_FOG_SECTIONS="1"
export VPIX_ATTRACT_LOCK="1"
export VPIX_RIDE_MUSIC_GAIN="0.7"
export VPIX_MOVE_STICK="1"
export VPIX_CAPE="1"
export VPIX_SEATED="auto"
export VPIX_STICK_TURN="1"
export VPIX_SEAT_BACK="350"
export VPIX_EYE_NO_REF="1"
export VPIX_VIDEO_BOARD="$RIDE/gainesphere_intro_wide.mp4"
export VPIX_RAVE="2"
export VPIX_HELL="$RIDE/props_pod"
export VPIX_HELL_STAGE="4"
export VPIX_MALLRIDE="$RIDE/mallride"
export VPIX_MUSEUM_ROOMS="$RIDE/museum_rooms.txt"
export VPIX_TRACK_FILE="$RIDE/museum_track_s2.txt"
export VPIX_ORB_HALL_END="16000"
export VPIX_MUSEUM_PLACE="$RIDE/museum_place.txt"
export VPIX_SKIP_TUTORIAL="-1"
export VPIX_MALLRIDE_PROPS="$RIDE/props_pod;$RIDE/props_mall;$RIDE/props_cc0"
export VPIX_MALLRIDE_STAGE="5"
export VPIX_STAGE_MUSIC="4=$RIDE/music/ride2_hell_take2.mp3|128;5=$RIDE/music/ride2_mall_take1.mp3|128"
export VPIX_NARRATION="$RIDE/narration"
export VPIX_ORB_HALL="$RIDE/orb_hall"
export VPIX_ENDING="$RIDE/ending"
export VPIX_REDEYE_CABS="$RIDE/props_pod/CAB_REDEYE_WRESTLEFEST.BIN"
export VPIX_BALL_CHASE="$ENG/phantom_assets/MODELS/PFBALL"
export VPIX_THANKS_BOARDS="$RIDE/thanks_boards"
export VPIX_DEVILMASTER="$RIDE/devilmaster"
export VPIX_DM_AT="40"

# parts made from your own other games (skipped when that game is not there): the Dactyl that snatches slow riders and the museum's visitor
DAC=""
while IFS= read -r f; do
    [ "$(basename "$(dirname "$f")" | tr 'a-z' 'A-Z')" = "OBJECTS" ] && { DAC="$f"; break; }
done < <(find "$GAMES" -type f -iname 'DACTYL.BIN' 2>/dev/null)
if [ -n "$DAC" ]; then
    export VPIX_DACTYL="$DAC"
    HUM="$(find "$(dirname "$DAC")" -maxdepth 1 -type f -iname 'HUMAN.BIN' | head -n1)"
    if [ -n "$HUM" ]; then export VPIX_MUSEUM_GUESTS="$HUM|1800|7"; else unset VPIX_MUSEUM_GUESTS; fi
else
    unset VPIX_DACTYL VPIX_MUSEUM_GUESTS
fi

export VPIX_VR=0                       # no headset runtime on Linux: window / side-by-side mode
export VPIX_VOICE=0                    # voice chat is only for linked games
export VPIX_NET_LOCAL=1
export VPIX_VOICE_VOL_FILE="$SETTINGS/voice_pods.txt"
# VPIX_SBS / VPIX_SBS_MONITOR / VPIX_WIN_W / VPIX_WIN_H come from your environment as they are

echo "Phantom Freight: $EXE"
echo "game layer: $OV"
echo "ride files: $RIDE"
echo "set-up log: $LOGS/phantom_mod.log"
echo "config    : $CONF"
echo "logs      : $LOGS/phantom and $LOGS/phantom.render"
cd "$ROOT" && exec "$DOSBOX" -conf "$CONF" -nopromptfolder
