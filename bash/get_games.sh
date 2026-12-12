#!/bin/bash
# MallVR - "GET GAMES" for Linux: the bash version of the launcher's GET GAMES button (launcher/MallGetGames.cs).
# It fetches the community-preserved game files listed in getgames.txt from archive.org, checks them against the list's size and SHA-1,
# unpacks them into games/ the way the list says, and marks each item as got (games/.got_<id>).
#
#   ./get_games.sh              show the list and ask which to get (a = all, q = quit)
#   ./get_games.sh list         just show the list and what you already have
#   ./get_games.sh all          get everything you do not have yet
#   ./get_games.sh su2000 ...   get these items (the ids are in the list)
#   ./get_games.sh --force su2000   get an item again even though it is marked as got
#
# Put this file in the "dosbox-x" folder (the one with games/ and src/). The list is read from getgames.txt next to this file or from
# ../launcher/getgames.txt (the MallVR files); a built-in copy of the shipped list is used when neither exists. Files come ONLY from
# https://archive.org/download/<item>/<file>. A download that is interrupted carries on where it stopped when you run the command again;
# a download whose SHA-1 does not match the list is deleted.
# Needs: curl, sha1sum, unzip (zip items), and 7z / 7zz / 7za / 7zr or bsdtar for the .7z items:  sudo apt install curl unzip 7zip
# Different from Windows: the Windows button also looks for a newer, signed copy of the list on the Gainesphere website. This script does not
# fetch lists from the network (it would have to check the RSA signature); to use a newer list, save it as getgames.txt next to this file.
# Overridable: GAMES (default ./games), LIST (path of a list file). GETGAMES_BASE changes the download address (for testing only).
set -u
export LC_ALL=C
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
GAMES="${GAMES:-$ROOT/games}"
BASE="${GETGAMES_BASE:-https://archive.org/download}"
UA="MallVR-Linux (gainesphere.com)"
DL="$GAMES/_downloads"

die() { echo "get_games.sh: $*" >&2; exit 2; }

# ---- the shipped list (used when no getgames.txt is found) ----
builtin_list() { cat << 'EOF'
su2000|SU2000 HDD DUMP|DACTYL NIGHTMARE 1+2, ZONE HUNTER, GHOST TRAIN + 5 MORE|su2000-hdd-files|Virtuality SU2000 HDD Dump.7z|181544884|f038d6241d06e9e2570d485e09c29dc649c6c5cd|7z-keep:(Simon's)
pacman|PAC-MAN VR CD|PAC-MAN VR (NEEDS THE SU2000 DUMP TOO)|drive-download-20240331T000417Z-001|drive-download-20240331T000417Z-001.zip|131982809|47e735476fa4ef96d6db20e9bd86370e34c8bb28|zip-cd-inner:pacman.zip
su3000|SU3000 HDD DUMP|TOTAL RECOIL, ZERO HOUR, ZENECA MIGRAINE|su3000|su3000.zip|227862673|3e8ab069f32d3d15e5c6e92e873dd383206a4d7a|zip
buggy|BUGGY BALL DATA|BUGGY BALL|buggy.-7z|Buggy.7z|10707383|921112674a92997eb0d66c0e1fff359a7560d4f6|7z-keep:BALL
EOF
}
list_text() {
    for f in "${LIST:-}" "$ROOT/getgames.txt" "$ROOT/../launcher/getgames.txt"; do
        [ -n "$f" ] && [ -r "$f" ] && { cat "$f"; return; }
    done
    builtin_list
}

# ---- parse the list (same checks as the Windows launcher) ----
P_ID=(); P_TITLE=(); P_GIVES=(); P_ITEM=(); P_FILE=(); P_SIZE=(); P_SHA=(); P_UN=()
trim() { local s="$1"; s="${s#"${s%%[![:space:]]*}"}"; s="${s%"${s##*[![:space:]]}"}"; printf '%s' "$s"; }
parse_list() {
    local raw l f0 f1 f2 f3 f4 f5 f6 f7 rest id sha un item file size
    while IFS= read -r raw || [ -n "$raw" ]; do
        l="$(trim "${raw%$'\r'}")"
        [ -z "$l" ] && continue
        case "$l" in \#*) continue;; esac
        IFS='|' read -r f0 f1 f2 f3 f4 f5 f6 f7 rest <<< "$l"
        id="$(trim "$f0")"; id="${id,,}"; item="$(trim "$f3")"; file="$(trim "$f4")"; size="$(trim "$f5")"; sha="$(trim "$f6")"; sha="${sha,,}"; un="$(trim "$f7")"
        [[ "$id" =~ ^[a-z0-9_-]+$ ]] || continue
        [[ "$size" =~ ^[0-9]+$ ]] && [ "$size" -gt 0 ] || continue
        [[ "$sha" =~ ^[0-9a-f]{40}$ ]] || continue
        [ -n "$item" ] && [ -n "$file" ] || continue
        case "$item" in */*|*..*) continue;; esac
        case "$file" in *..*) continue;; esac
        case "$un" in 7z|7z-keep:*|zip|zip-cd|zip-cd-inner:*|zip-su3k:*|zip-in:*|7z-sub:*) ;; *) continue;; esac
        P_ID+=("$id"); P_TITLE+=("$(trim "$f1")"); P_GIVES+=("$(trim "$f2")"); P_ITEM+=("$item"); P_FILE+=("$file"); P_SIZE+=("$size"); P_SHA+=("$sha"); P_UN+=("$un")
    done < <(list_text)
}

urlenc() {      # Uri.EscapeDataString
    local s="$1" out="" c i
    for ((i = 0; i < ${#s}; i++)); do
        c="${s:i:1}"
        case "$c" in [A-Za-z0-9.~_-]) out+="$c";; *) out+="$(printf '%%%02X' "'$c")";; esac
    done
    printf '%s' "$out"
}
have() { [ -e "$GAMES/.got_$1" ]; }
mb() { echo $(( ($1 + 1048575) / 1048576 )); }
free_bytes() { df -Pk "$1" 2>/dev/null | awk 'NR == 2 { print $4 * 1024 }'; }

# ---- unpacking ----
move_into() {   # a file or folder to its place; an existing folder is merged (files replaced)
    local src="$1" dst="$2"
    if [ -f "$src" ]; then rm -f "$dst"; mv -f "$src" "$dst"; return; fi
    if [ ! -d "$dst" ]; then mv "$src" "$dst"; return; fi
    cp -a --remove-destination "$src"/. "$dst"/ && rm -rf "$src"
}
sevenz_tool() { local t; for t in 7zz 7z 7za 7zr; do command -v "$t" >/dev/null 2>&1 && { echo "$t"; return; }; done; command -v bsdtar >/dev/null 2>&1 && echo bsdtar; }

un7z() {        # archive, keep ("" = everything, "name" = only that folder, "a>b>c" = the 7z-sub form)
    local a="$1" keep="$2" tmp="$DL/_unpack" tool d name
    tool="$(sevenz_tool)"
    [ -n "$tool" ] || { echo "no 7z tool found: sudo apt install 7zip (or p7zip-full, or libarchive-tools); the archive is kept in $DL" >&2; return 1; }
    rm -rf "$tmp"; mkdir -p "$tmp"
    if [ "$tool" = bsdtar ]; then bsdtar -xf "$a" -C "$tmp"; else "$tool" x -y -bso0 -bsp0 -o"$tmp" "$a" >/dev/null; fi || { rm -rf "$tmp"; echo "could not unpack $a" >&2; return 1; }
    local sub0 sub1 sub2; IFS='>' read -r sub0 sub1 sub2 <<< "$keep"
    if [ -n "$sub2" ]; then                                     # 7z-sub: folder name part > sub folder > new folder in games
        local from=""
        while IFS= read -r d; do
            name="${d##*/}"
            if [[ "$name" == *"$sub0"* ]] && [ -d "$d/$sub1" ]; then from="$d/$sub1"; break; fi
        done < <(find "$tmp" -mindepth 1 -type d | sort)
        [ -n "$from" ] || { rm -rf "$tmp"; echo "the archive has no folder $sub1" >&2; return 1; }
        mkdir -p "$GAMES/$sub2"; move_into "$from" "$GAMES/$sub2/$sub1"; rm -rf "$tmp"; return 0
    fi
    local tops=()
    if [ -n "$keep" ]; then
        local all=(); while IFS= read -r d; do all+=("$d"); done < <(find "$tmp" -mindepth 1 -type d | sort)
        for d in "${all[@]}"; do [ "$(echo "${d##*/}" | tr 'A-Z' 'a-z')" = "$(echo "$keep" | tr 'A-Z' 'a-z')" ] && { tops+=("$d"); break; }; done   # the folder with exactly that name (ignoring case) first...
        if [ ${#tops[@]} -eq 0 ]; then for d in "${all[@]}"; do [[ "${d##*/}" == *"$keep"* ]] && { tops+=("$d"); break; }; done; fi   # ...else the first whose name contains it
        [ ${#tops[@]} -gt 0 ] || { rm -rf "$tmp"; echo "the archive has no folder $keep" >&2; return 1; }
    else
        while IFS= read -r d; do tops+=("$d"); done < <(find "$tmp" -mindepth 1 -maxdepth 1 | sort)
    fi
    for d in "${tops[@]}"; do move_into "$d" "$GAMES/${d##*/}"; done
    rm -rf "$tmp"
}

unzip_to() {    # archive, destination, cd-only (1 = just the .CUE / .BIN files, flat), skip (a file name at the top to leave out)
    local a="$1" to="$2" cdonly="$3" skip="${4:-}" rc
    mkdir -p "$to"
    if [ "$cdonly" = 1 ]; then unzip -q -o -j -C "$a" '*.cue' '*.bin' -d "$to"; rc=$?
    elif [ -n "$skip" ]; then unzip -q -o -C "$a" -d "$to" -x "$skip"; rc=$?
    else unzip -q -o "$a" -d "$to"; rc=$?; fi
    [ $rc -le 1 ] || { [ "$cdonly" = 1 ] && [ $rc -eq 11 ]; } || { echo "could not unzip $a (unzip exit code $rc)" >&2; return 1; }
}
extract_one() { # archive, lower-case tail of a name inside it, output file: the first file whose name ends so
    local a="$1" tail="$2" out="$3" n esc
    while IFS= read -r n; do
        case "$n" in */) continue;; esac
        [[ "${n,,}" == *"$tail" ]] || continue
        esc="$(printf '%s' "$n" | sed 's/[][*?\\]/\\&/g')"
        unzip -p "$a" "$esc" > "$out" && return 0
    done < <(unzip -Z1 "$a" 2>/dev/null)
    return 1
}
su3k_drive() {  # the SU3000 drive's root: the folder holding ZERO/ZERO.EXE, wherever it is under games
    local f d
    while IFS= read -r f; do
        d="$(dirname "$f")"
        [ "$(basename "$d" | tr 'a-z' 'A-Z')" = ZERO ] && { dirname "$d"; return 0; }
    done < <(find "$GAMES" -type f -iname 'ZERO.EXE' 2>/dev/null)
    return 1
}

# ---- one item ----
download() {    # url, part file, size
    local url="$1" part="$2" size="$3" have=0 tries rc
    for ((tries = 1; tries <= 8; tries++)); do
        have=0; [ -f "$part" ] && have="$(stat -c %s "$part")"
        [ "$have" -ge "$size" ] && return 0
        local prog=(-sS); [ -t 2 ] && prog=(--progress-bar)
        if [ "$have" -gt 0 ]; then curl -fL "${prog[@]}" -A "$UA" --connect-timeout 30 --speed-time 60 --speed-limit 1 -C - -o "$part" "$url"; rc=$?
        else curl -fL "${prog[@]}" -A "$UA" --connect-timeout 30 --speed-time 60 --speed-limit 1 -o "$part" "$url"; rc=$?; fi
        have=0; [ -f "$part" ] && have="$(stat -c %s "$part")"
        [ "$have" -ge "$size" ] && return 0
        [ $rc -eq 33 ] && rm -f "$part"          # the server cannot resume: start again
        [ $tries -lt 8 ] && { echo "  connection problem (curl $rc), trying again in 5 s..." >&2; sleep 5; }
    done
    echo "download failed (curl $rc): run the command again to resume" >&2
    return 1
}

get_one() {
    local i="$1" id file size sha un item done part need free h inner
    id="${P_ID[i]}"; file="${P_FILE[i]}"; size="${P_SIZE[i]}"; sha="${P_SHA[i]}"; un="${P_UN[i]}"; item="${P_ITEM[i]}"
    mkdir -p "$DL"
    if [[ "$un" == zip-su3k:* ]] && ! su3k_drive >/dev/null; then echo "$id: get the SU3000 dump first" >&2; return 1; fi
    done="$DL/$file"; part="$done.part"
    need=$((size * 4)); free="$(free_bytes "$GAMES")"
    if [ ! -e "$done" ] && [ -n "$free" ] && [ "$free" -lt "$need" ]; then
        echo "$id: not enough free space: $(( need / 1048576 )) MB needed, $(( free / 1048576 )) MB free" >&2; return 1
    fi
    if [ ! -e "$done" ]; then
        echo "$id: downloading $file ($(mb "$size") MB) from ${BASE#*://}..."
        download "$BASE/$(urlenc "$item")/$(urlenc "$file")" "$part" "$size" || return 1
        mv -f "$part" "$done"
    fi
    echo "$id: checking the download..."
    h="$(sha1sum "$done" | cut -d' ' -f1)"
    if [ "$h" != "$sha" ]; then rm -f "$done"; echo "$id: the download was damaged and was deleted: run the command again" >&2; return 1; fi
    echo "$id: unpacking..."
    case "$un" in
        7z) un7z "$done" "" ;;
        7z-keep:*) un7z "$done" "${un#7z-keep:}" ;;
        7z-sub:*) un7z "$done" "${un#7z-sub:}" ;;
        zip-in:*) unzip_to "$done" "$GAMES/${un#zip-in:}" 0 ;;
        zip) unzip_to "$done" "$GAMES" 0 ;;
        zip-cd) unzip_to "$done" "$GAMES" 1 ;;
        zip-su3k:*) unzip_to "$done" "$(su3k_drive)/${un#zip-su3k:}" 0 "DOS4GW.EXE" ;;
        zip-cd-inner:*)
            inner="$DL/_inner.zip"
            if extract_one "$done" "$(echo "${un#zip-cd-inner:}" | tr 'A-Z' 'a-z')" "$inner"; then unzip_to "$inner" "$GAMES" 1 && rm -f "$inner"
            else rm -f "$inner"; unzip_to "$done" "$GAMES" 1; fi ;;
    esac || return 1
    printf '%s %s\r\n' "$(date '+%Y-%m-%d %H:%M')" "$file" > "$GAMES/.got_$id"
    rm -f "$done"
    echo "$id: done. ${P_GIVES[i]}"
}

# ---- the list on screen ----
show_list() {
    local i st n=${#P_ID[@]}
    echo "games folder: $GAMES"
    for ((i = 0; i < n; i++)); do
        if have "${P_ID[i]}"; then st="GOT   "; else st="      "; fi
        printf '%2d. [%s] %-8s %-26s %5s MB  %s\n' $((i + 1)) "$st" "${P_ID[i]}" "${P_TITLE[i]}" "$(mb "${P_SIZE[i]}")" "${P_GIVES[i]}"
    done
}
index_of() { local i; for ((i = 0; i < ${#P_ID[@]}; i++)); do [ "${P_ID[i]}" = "$1" ] && { echo "$i"; return 0; }; done; return 1; }

# ---- start ----
for t in curl sha1sum; do command -v "$t" >/dev/null 2>&1 || die "$t is needed (sudo apt install curl)"; done
parse_list
[ ${#P_ID[@]} -gt 0 ] || die "no usable items in the list"
mkdir -p "$GAMES" || die "cannot create $GAMES"
trap 'echo; echo "stopped: run the command again to carry on"; exit 130' INT

FORCE=0; ARGS=()
for a in "$@"; do [ "$a" = "--force" ] && FORCE=1 || ARGS+=("$a"); done
TODO=()
if [ ${#ARGS[@]} -eq 0 ]; then
    show_list
    if [ -t 0 ]; then
        printf 'number to get (a = all you do not have, q = quit): '; read -r ans
        case "${ans,,}" in
            q|"") exit 0;;
            a|all) ARGS=(all);;
            *) [[ "$ans" =~ ^[0-9]+$ ]] && [ "$ans" -ge 1 ] && [ "$ans" -le ${#P_ID[@]} ] || die "not a number from the list"; ARGS=("${P_ID[$((ans - 1))]}");;
        esac
    else exit 0; fi
fi
case "${ARGS[0]}" in
    list) show_list; exit 0;;
    all) for ((i = 0; i < ${#P_ID[@]}; i++)); do have "${P_ID[i]}" || TODO+=("$i"); done;;
    *) for a in "${ARGS[@]}"; do idx="$(index_of "${a,,}")" || die "no item called $a (ids: ${P_ID[*]})"; TODO+=("$idx"); done;;
esac
[ ${#TODO[@]} -gt 0 ] || { echo "nothing to get: you have everything in the list"; exit 0; }
FAILED=0
for i in "${TODO[@]}"; do
    if have "${P_ID[i]}" && [ $FORCE -eq 0 ]; then echo "${P_ID[i]}: already got (use --force to get it again)"; continue; fi
    get_one "$i" || FAILED=1
done
exit $FAILED
