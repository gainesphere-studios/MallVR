#!/bin/bash
# MallVR - Dactyl Nightmare v1.03 (the separate "Dactyl 1.03" folder) launcher for Linux: solo, window or side-by-side stereo.
# A hand translation of what the Windows launcher (play.ps1 + games.ps1) does for this one game:
# finds the game, prepares its DOS drive, writes a DOSBox-X config, sets the game's VPIX_* switches, starts DOSBox-X.
#
# Put this file in the "dosbox-x" folder (the one with src/ and games/) and run:   ./play_dac103.sh
# Side-by-side stereo for your headset:   VPIX_SBS=full ./play_dac103.sh     (or half)
#   VPIX_SBS_MONITOR=2 picks the 2nd display; VPIX_WIN_W / VPIX_WIN_H set the window size.
# Overridable: DOSBOX (default ./src/dosbox-x), GAMES (./games), HOOKS (looks for DAC103.hooks in ../hooks, then ../quest/hooks)
# Not covered: linked pods (this build has none), and the game-options menu of the Windows launcher.
set -u
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
DOSBOX="${DOSBOX:-$ROOT/src/dosbox-x}"
GAMES="${GAMES:-$ROOT/games}"
LOGS="${LOGS:-$ROOT/logs}"
SETTINGS="${SETTINGS:-$ROOT/settings}"
WANT_SHA1=08ee6902a71fac9c83642456a546f72328765c86      # DAC.EXE v01.03.00; the hook table was built against it
                                                        # (the SU2000 HDD dump has a different DAC.EXE, v1.04 - that is the other script)

die() { echo "play_dac103.sh: $*" >&2; exit 2; }
[ -x "$DOSBOX" ] || die "no DOSBox-X at $DOSBOX (build it first, or set DOSBOX=...)"

# the hook table (DAC103.patch next to it is picked up automatically)
HOOKS=""
for d in "${HOOKS_DIR:-}" "$ROOT/../hooks" "$ROOT/../quest/hooks"; do
    [ -n "$d" ] && [ -r "$d/DAC103.hooks" ] && { HOOKS="$d/DAC103.hooks"; break; }
done
[ -n "$HOOKS" ] || die "no DAC103.hooks found (looked in ../hooks and ../quest/hooks; set HOOKS_DIR=...)"

# the game: <drive root>/DAC/DAC.EXE with the v1.03 SHA-1 (the SU2000 dump has a different DAC.EXE)
EXE=""
while IFS= read -r f; do
    [ -n "$f" ] || continue
    if [ "$(sha1sum "$f" | cut -d' ' -f1)" = "$WANT_SHA1" ]; then EXE="$f"; break; fi
done < <(find "$GAMES" -type f -iname 'DAC.EXE' -ipath '*/DAC/DAC.EXE' 2>/dev/null)
[ -n "$EXE" ] || die "Dactyl Nightmare v1.03 not found (no DAC/DAC.EXE with SHA-1 $WANT_SHA1 under $GAMES)"
GAMEDIR="$(dirname "$EXE")"
DRIVEC="$(dirname "$GAMEDIR")"                          # the "Dactyl 1.03" folder

# This build came as just its game folder. The DOS drive around it (CONFIG.VPC, DOS4GW in UTILS ...) is copied once from
# the SU2000 HDD dump, as the Windows launcher does - so the dump has to be somewhere inside games/ too.
SU=""
while IFS= read -r u; do
    r="$(dirname "$(dirname "$u")")"
    [ "$r" = "$DRIVEC" ] && continue
    [ -e "$r/CONFIG.VPC" ] && [ -d "$r/DOS" ] && { SU="$r"; break; }
done < <(find "$GAMES" -type f -iname 'DOS4GW.EXE' -ipath '*/UTILS/DOS4GW.EXE' 2>/dev/null | grep -i 'SU2000\|Disc Image' ; find "$GAMES" -type f -iname 'DOS4GW.EXE' -ipath '*/UTILS/DOS4GW.EXE' 2>/dev/null)
for n in CONFIG.VPC KEYWORD.VPC VPCEXEC.BAT UTILS DOS VPCSYS VPCTEMP; do
    [ -e "$DRIVEC/$n" ] && continue
    [ -n "$SU" ] || die "Dactyl 1.03 needs the SU2000 HDD dump too (for DOS, UTILS, CONFIG.VPC ...): put it inside games/"
    [ -e "$SU/$n" ] && { echo "copying $n from the SU2000 dump into $DRIVEC"; cp -r "$SU/$n" "$DRIVEC/"; }
done

# the game does not use a CD: an empty CD-ROM drive F:
mkdir -p "$ROOT/emptycd"

# disc-check signature: "CODE|NAME" from DAC.INF
INF="$(find "$GAMEDIR" -maxdepth 1 -type f -iname 'DAC.INF' | head -n1)"
SIG=""
if [ -n "$INF" ]; then
    C="$(tr -d '\r' < "$INF" | awk 'toupper($1)=="CODE"{ $1=""; sub(/^ +/,""); print; exit }')"
    N="$(tr -d '\r' < "$INF" | awk 'toupper($1)=="NAME"{ $1=""; sub(/^ +/,""); print; exit }')"
    SIG="$C|$N"
fi

mkdir -p "$LOGS" "$SETTINGS"
CONF="$LOGS/dac103.conf"
rm -f "$LOGS"/dac103 "$LOGS"/dac103.fifo "$LOGS"/dac103.memw "$LOGS"/dac103.render "$LOGS"/dac103.scene 2>/dev/null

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
cd \\dac
dac /vcc /d > c:\\gameout.txt
exit
EOF

# ---- the game's switches (play.ps1 sets exactly these for Dactyl Nightmare v1.03; everything else is the launcher's default) ----
export VPIX_PLAY=1
export VPIX_LOG="$LOGS/dac103"
export VPIX_HOOKS="$HOOKS"
export VPIX_SETTINGS="$SETTINGS/vpix_settings.txt"
export VPIX_CDSIG="$SIG"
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
export VPIX_SNOW='1'
export VPIX_HIDE_OWN_HEAD='1'
export VPIX_CROUCH='1'
export VPIX_HOLD_VIEW='1'
export VPIX_HAPTIC='dactwep=g:50:0.8,ouch=b:160:1,femouch=b:160:1,bodhit=b:120:0.9'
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
export VPIX_BLIT_PRIORITY='1'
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
export VPIX_HIDE_DEATH_BOX='1'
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
export VPIX_VOICE=0                    # voice chat is only for linked games
export VPIX_NET_LOCAL=1
export VPIX_VOICE_VOL_FILE="$SETTINGS/voice_pods.txt"
# VPIX_SBS / VPIX_SBS_MONITOR / VPIX_WIN_W / VPIX_WIN_H come from your environment as they are

echo "Dactyl Nightmare v1.03: $EXE"
echo "hooks     : $HOOKS"
echo "config    : $CONF"
echo "logs      : $LOGS/dac103 and $LOGS/dac103.render"
cd "$ROOT" && exec "$DOSBOX" -conf "$CONF" -nopromptfolder
