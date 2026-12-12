#!/bin/bash
# Phantom Freight (Halloween 2026): Linux version of MallVR's launcher/phantom_mod.ps1 in bash (the text rewriting is done by awk).
# Makes Phantom Freight's changed Ghost Train files from the PLAYER'S OWN Ghost Train files at launch (nothing of the game is shipped):
#   phantom_mod.sh --src <Ghost Train RUNFILES> --dst <Phantom Freight layer>/GHOST/RUNFILES --monsters <engine>/phantom_monsters --assets <engine>/phantom_assets
# Steps: zombie / enemy copies in SECTIONn.ASS, a random monster of the night (GHOST1-8.VST), the critter ball (barriers), the full ride's
# track order (TRACK.DBS), and the museum section cleared of enemies.
set -u
export LC_ALL=C
SRC=""; DST=""; MONSTERS=""; ASSETS=""
while [ $# -gt 0 ]; do
    case "$1" in
        --src) SRC="$2"; shift 2;; --dst) DST="$2"; shift 2;; --monsters) MONSTERS="$2"; shift 2;; --assets) ASSETS="$2"; shift 2;;
        *) echo "phantom_mod.sh: unknown option $1" >&2; exit 2;;
    esac
done
[ -n "$SRC" ] && [ -n "$DST" ] || { echo "usage: phantom_mod.sh --src <RUNFILES> --dst <layer>/GHOST/RUNFILES [--monsters <dir>] [--assets <dir>]" >&2; exit 2; }
mkdir -p "$DST" || exit 1
ci_find() { find "$1" -maxdepth 1 -iname "$2" 2>/dev/null | head -n1; }   # a file or folder whatever its letter case

# ---- zombie / enemy copies in every SECTIONn.ASS ----
# type -> sideways offset (game units, + = the body's right) of its copy. Not copied: barriers, rocks, switches, timers, quakes, the dragon /
# devil bosses and the scripted wolves (their own logic). Copy number k + 500 (originals stay below 100).
find "$SRC" -maxdepth 1 -type f -iname 'SECTION*.ASS' | sort -f | while IFS= read -r f; do
    name="$(basename "$f")"; cnt="$DST/.count.$$"
    awk -v cnt="$cnt" '
    function isword(c) { return c ~ /[A-Za-z0-9_]/ }
    function fmt(v,   s) { s = sprintf("%.3f", v); if (index(s, ".")) { sub(/0+$/, "", s); sub(/\.$/, "", s) } return s }
    # find the first CCP reference (CCP_<T>::<n> or CCPADD_/CCPREM_<T>_<n>[A-Z]) in l; sets P, ML, G1, T, DIG
    function findref(l,   from, s, mt, after, c1, c2, k, rest) {
        from = 1
        while (from <= length(l)) {
            s = substr(l, from)
            if (!match(s, RX)) return 0
            P = from + RSTART - 1; ML = RLENGTH
            if (P > 1 && isword(substr(l, P - 1, 1))) { from = P + 1; continue }          # \b before CCP
            after = substr(l, P + ML); c1 = substr(after, 1, 1); c2 = substr(after, 2, 1)
            if (!((c1 == "" || !isword(c1)) || (c1 ~ /[A-Z]/ && (c2 == "" || !isword(c2))))) { from = P + 1; continue }   # (?=[A-Z]?\b)
            mt = substr(l, P, ML)
            if (substr(mt, 1, 4) == "CCP_") { k = index(mt, "::"); T = substr(mt, 5, k - 5); DIG = substr(mt, k + 2); G1 = "CCP_" T "::" }
            else { rest = substr(mt, 8); k = index(rest, "_"); T = substr(rest, 1, k - 1); DIG = substr(rest, k + 1); G1 = substr(mt, 1, 7) T "_" }
            return 1
        }
        return 0
    }
    BEGIN {
        RS = "\r\n|\n|\r"; ORS = "\r\n"; PI = 3.14159265358979
        OFF["SKEL"] = 1400; OFF["BAT"] = 1200; OFF["GOB"] = 1400; OFF["DEM"] = 1600; OFF["GARG"] = 1600; OFF["BT"] = 1800; OFF["GHL"] = 1400; OFF["RMAN"] = 1600
        TY = "SKEL|BAT|GOB|DEM|GARG|BT|GHL|RMAN"
        RX = "CCP_(" TY ")::[0-9]+|CCP(ADD|REM)_(" TY ")_[0-9]+"
        XYZ = "XYZ[[:space:]]+[^[:space:]]+[[:space:]]+[^[:space:]]+[[:space:]]+[^[:space:]]+[[:space:]]+AZELTW[[:space:]]+[^[:space:]]+"
        added = 0
    }
    {
        l = $0; print l
        if (!findref(l)) next
        p = P; ml = ML; g1 = G1; t = T; dig = DIG
        nn = sprintf("%0" length(dig) "d", dig + 500)
        copy = substr(l, 1, p - 1) g1 nn substr(l, p + ml)
        if (substr(g1, 1, 4) == "CCP_" && copy ~ /^[[:space:]]*POSITION/ && match(copy, XYZ)) {
            s0 = RSTART; ml2 = RLENGTH; seg = substr(copy, s0, ml2)
            # tokens: XYZ x y z AZELTW az, and the whitespace between them
            r = seg; tok[0] = ""; for (i = 1; i <= 6; i++) { match(r, /^[^[:space:]]+/); tok[i] = substr(r, 1, RLENGTH); r = substr(r, RLENGTH + 1); if (i < 6) { match(r, /^[[:space:]]+/); gap[i] = substr(r, 1, RLENGTH); r = substr(r, RLENGTH + 1) } }
            x = tok[2] + 0; y = tok[3] + 0; az = tok[6] + 0
            x += OFF[t] * cos(az); y += OFF[t] * sin(az)
            copy = substr(copy, 1, s0 - 1) "XYZ" gap[1] fmt(x) gap[2] fmt(y) gap[3] tok[4] gap[4] "AZELTW" gap[5] tok[6] substr(copy, s0 + ml2)
        }
        print copy; added++
    }
    END { print added > cnt; close(cnt) }
    ' "$f" > "$DST/$name"
    echo "$name: $(cat "$cnt") lines added"; rm -f "$cnt"
done

# ---- Monster of the night: Ghost Train's ghost is a flat 8-frame picture (BITMAPS/16BIT/GHOST1-8.VST). Each ride a monster is picked at
# random from phantom_monsters/<n>/ and put in its place.
GH="$(dirname "$DST")"                                   # <layer>/GHOST
if [ -n "$MONSTERS" ] && [ -d "$MONSTERS" ]; then
    SETS=()
    for d in "$MONSTERS"/*/; do
        [ -d "$d" ] || continue
        [ "$(find "$d" -maxdepth 1 -type f -iname 'GHOST*.VST' | wc -l)" = 8 ] && SETS+=("${d%/}")
    done
    if [ ${#SETS[@]} -gt 0 ]; then
        PICK="${SETS[RANDOM % ${#SETS[@]}]}"
        mkdir -p "$GH/BITMAPS/16BIT"
        find "$PICK" -maxdepth 1 -type f -iname 'GHOST*.VST' -exec cp {} "$GH/BITMAPS/16BIT/" \;
        echo "monster of the night: $(basename "$PICK")"
    fi
fi

# ---- Critter ball: the track barriers (MANTYPE 3, models 32-39, the 8 parts that fly apart) become a ball of snarling critters. Our own
# models + barrier type come from phantom_assets (same paths as under GHOST/); MODELS.DBS is the player's own list with those 8 lines
# pointed at them.
if [ -n "$ASSETS" ] && [ -d "$ASSETS" ]; then
    mkdir -p "$GH"; cp -r "$ASSETS"/. "$GH"/
    MD="$(ci_find "$SRC" 'MODELS.DBS')"
    awk '
    BEGIN { RS = "\r\n|\n|\r"; ORS = "\r\n" }
    { l = $0; m = tolower(l)
      if (match(m, /^model[ \t\r\n\f\v]+3[2-9][ \t\r\n\f\v]+models\\barrier\\[^ \t\r\n\f\v]+/)) {
          match(m, /^model[[:space:]]+/); a = RLENGTH; g1 = substr(l, 1, a); num = substr(l, a + 1, 2)
          r = substr(l, a + 3); match(r, /^[[:space:]]+/); g3 = substr(r, 1, RLENGTH)
          l = g1 num g3 "models\\pfball\\ball_" (num - 32) ".bin"
      }
      print l }' "$MD" > "$DST/MODELS.DBS"
    echo "barriers: critter balls"
fi

# ---- The full ride's order: TRACK.DBS = the original sections 1, 3, 4, 6, then section 5 (hell, stage 4), section 2 (the museum, stage 5:
# flat), section 7 (the end of the line: its end finishes the ride, so it stays last), then the tutorial.
{ for k in 1 3 4 6 5 2 7; do printf 'runfiles\\\\section%s.ass\r\n' "$k"; done; printf 'runfiles\\\\tutorial.ass\r\n'; } > "$DST/TRACK.DBS"
echo "TRACK.DBS: sections 1, 3, 4, 6, 5, 2, 7 + tutorial"

# ---- The museum's section is just the ride: every enemy and barrier in it goes 200 m under the ground and the markers that bring them on
# come off the track (the names stay declared: the game still finds them)
SEC="$DST/SECTION2.ASS"
[ -e "$SEC" ] || cp "$(ci_find "$SRC" 'SECTION2.ASS')" "$SEC"
awk '
function isword(c) { return c ~ /[A-Za-z0-9_]/ }
BEGIN {
    RS = "\r\n|\n|\r"; ORS = "\r\n"
    EN = "WOLF[0-9]|BAR|BAT|BT|GHL|SKEL|GOB|DEM|GARG|RMAN|BUF"
    PRE = "POSITION[[:space:]]+CCP_(" EN ")::[0-9]+[[:space:]]+XYZ[[:space:]]+"
    DEL = "^[ \t]*(ADD|POSITION|PRIORITY)[ \t]+CCPADD_(" EN "|REN)_[0-9]+"
}
{
    l = $0; out = ""
    while (match(l, PRE)) {
        rs = RSTART; rl = RLENGTH; g1 = substr(l, 1, rs + rl - 1); rest = substr(l, rs + rl)
        if (match(rest, /^[^[:space:]]+[[:space:]]+[^[:space:]]+[[:space:]]+[^[:space:]]+/)) {
            n = split(substr(rest, 1, RLENGTH), a, /[[:space:]]+/); rest = substr(rest, RLENGTH + 1)
            out = out g1 a[1] "  " a[2] "  -200000"; l = rest
        } else { out = out substr(l, 1, rs); l = substr(l, rs + 1) }
    }
    l = out l
    if (match(l, DEL)) { after = substr(l, RLENGTH + 1); c1 = substr(after, 1, 1); c2 = substr(after, 2, 1)
        if ((c1 == "" || !isword(c1)) || (c1 ~ /[A-Z]/ && (c2 == "" || !isword(c2)))) next }
    print l
}' "$SEC" > "$SEC.new" && mv "$SEC.new" "$SEC"
echo "SECTION2.ASS: the museum cleared of enemies"
