#!/usr/bin/env bash
# play.sh - play Doom Multiverse on Freedoom 2's first level, and watch it again.
#
#   ./play.sh                 play, in a window; the session is saved in sessions/
#   ./play.sh replay [FILE]   watch a session again (the last one, if no FILE)
#   ./play.sh video [FILE]    make it a video, FILE.mp4 (needs ffmpeg)
#   ./play.sh bot             watch the bot play (saved in sessions/ too)
#   ./play.sh view [FILE]     see it in 3D: a page in sessions/, opened in your browser
#
# Doom options go after the command: ./play.sh play -skill 4 -fullscreen.
# A session keeps its options, so it replays the same.
#
# Keys: Doom's own, plus F split, Q timelines (arrows, Enter), C twice collapse,
# Tab automap, Esc end. Keys go by position, as in Doom: on AZERTY, Q is the A key.
# Before the game starts, it prints them, named as on your keyboard (if it guesses
# the layout wrong: MV_KEYBOARD=azerty, qwertz or qwerty ./play.sh).
#
# The first time, it builds the game and the map, and says what is missing.
set -eu
# paths given from where you are (a session, -config, -file...): absolute, before the cd
args=()
for a in "$@"; do
    case $a in
        play|replay|video|view|bot|help) ;;          # the command, not a path
        /*|-*) ;;
        *) if [ -e "$a" ]; then a=$PWD/$a; fi ;;
    esac
    args+=("$a")
done
set -- ${args[@]+"${args[@]}"}
cd "$(dirname "$0")"

GAME=build/src/chocolate-doom
MAP=maps/fd2map01.wad
APT="sudo apt install cmake gcc libsdl2-dev zdbsp python3 (and python3-numpy for the wall screens)"

say() { printf '%s\n' "$*" >&2; }
die() { say "$@"; exit 1; }
have() { command -v "$1" >/dev/null 2>&1; }
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
LOG=$TMP/log
quiet() { "$@" >"$LOG" 2>&1 || { tail -n 25 "$LOG" >&2; return 1; }; }   # its output only if it fails

[ "$(uname -s)" = Linux ] || die "Doom Multiverse runs on Linux only: it is built on fork, shared memory and /proc."

cmd=play
case "${1:-}" in
    play|replay|video|view|bot) cmd=$1; shift ;;
    help|-h|--help) sed -n '2,18p' "$(basename "$0")" | sed 's/^# \{0,1\}//'; exit 0 ;;
    ""|-*) ;;
    *) die "Unknown command '$1'. Try ./play.sh help" ;;
esac

# Freedoom 2, here or where a package put it
IWAD=
for f in "${DOOM_IWAD:-}" freedoom2.wad "${DOOMWADDIR:-/nonexistent}/freedoom2.wad" \
         /usr/share/games/doom/freedoom2.wad /usr/share/doom/freedoom2.wad /usr/local/share/games/doom/freedoom2.wad; do
    if [ -n "$f" ] && [ -f "$f" ]; then IWAD=$f; break; fi
done
[ -n "$IWAD" ] || die "Freedoom 2 is needed (it is free): get freedoom2.wad from https://freedoom.github.io/download.html
and put it next to play.sh (or: sudo apt install freedoom), then run ./play.sh again."

# the game
if [ ! -x "$GAME" ]; then
    have cmake && have cc || die "To build the game: $APT"
    say "Building the game (the first time only)..."
    # no sound in the multiverse (it plays with -nosound), so no sound or network libraries
    quiet cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_DISABLE_FIND_PACKAGE_FluidSynth=ON \
          -DENABLE_SDL2_MIXER=OFF -DENABLE_SDL2_NET=OFF &&
        quiet cmake --build build --target chocolate-doom -j "$(nproc)" ||
        die "The build failed (above). On Debian or Ubuntu: $APT"
fi

# the level, with the map the bot walks by and screens on its walls
if [ ! -f "$MAP" ]; then
    have python3 || die "python3 is needed to make the level. On Debian or Ubuntu: $APT"
    have zdbsp || die "zdbsp is needed to make the level. On Debian or Ubuntu: $APT"
    say "Making the level (the first time only)..."
    new=$TMP/fd2map01.wad           # Doom loads a -file as a WAD only if its name ends in .wad
    quiet python3 tools/navmesh.py "$IWAD" MAP01 "$new" || die "Could not make the level (above)."
    if python3 -c 'import numpy' 2>/dev/null; then
        # the screens go on the walls the bots look at, in a run of the level
        if quiet env SDL_VIDEODRIVER=dummy SDL_AUDIODRIVER=dummy "$GAME" -iwad "$IWAD" -file "$new" -warp 1 \
               -skill 3 -nosound -nomusic -multiverse -mvmode tree -mvmax 32 -mvrun 14000 -mvcollapse 3400 \
               -mvout "$TMP/run" &&
           quiet python3 tools/screens.py "$new" "$TMP/run"; then
            :
        else
            say "(No screens on the walls: the game works without them.)"
        fi
    else
        say "(No screens on the walls: choosing them needs numpy. The game works without them;"
        say " to add them later, install python3-numpy, delete $MAP and run ./play.sh again.)"
    fi
    mkdir -p maps
    mv "$new" "$MAP"
    # the level in 3D, for ./play.sh view (zdbsp is needed for it only here)
    if python3 -c 'import numpy' 2>/dev/null; then
        quiet python3 tools/export_session.py --mesh "$MAP" || say "(./play.sh view will make the 3D level when first used.)"
    fi
fi

if [ "$cmd" != video ] && [ "$cmd" != view ] && [ -z "${DISPLAY:-}${WAYLAND_DISPLAY:-}" ]; then
    die "No display: run it from a desktop session (./play.sh video or view work without one)."
fi

RUN=(-iwad "$IWAD" -file "$MAP" -warp 1 -skill 3 -nosound -nomusic
     -multiverse -mvmode tree -mvmax 32 -mvrun 40000 -mvplay)
mkdir -p sessions

# --- the guide printed before the game: the keys, named as on this keyboard ---

# Doom reads a key by its place on the keyboard (its scancode, also in the config
# files), so its name depends on the layout: the Q place is A on an AZERTY one.
layout=${MV_KEYBOARD:-}
if [ -z "$layout" ] && have gsettings; then         # GNOME: the layout in use first
    layout=$( { gsettings get org.gnome.desktop.input-sources mru-sources
                gsettings get org.gnome.desktop.input-sources sources; } 2>/dev/null |
              grep -o "'xkb', '[^']*'" | head -n 1 | cut -d"'" -f4 || true)
fi
if [ -z "$layout" ] && [ -f "$HOME/.config/kxkbrc" ]; then      # KDE
    layout=$(sed -n 's/^LayoutList=\([^,]*\).*/\1/p' "$HOME/.config/kxkbrc" | head -n 1)
fi
if [ -z "$layout" ] && have localectl; then
    layout=$(localectl status 2>/dev/null | sed -n 's/.*X11 Layout: *\([^,]*\).*/\1/p' | head -n 1 || true)
fi
if [ -z "$layout" ] && [ -f /etc/default/keyboard ]; then
    layout=$(sed -n 's/^XKBLAYOUT="\{0,1\}\([^",]*\).*/\1/p' /etc/default/keyboard | head -n 1)
fi
case $layout in
    *bepo*|*dvorak*|*colemak*|*neo*|*workman*) layout=other ;;
    azerty|fr|fr+*|be|be+*) layout=azerty ;;
    qwertz|de|de+*|at|at+*|ch|ch+*|cz|cz+*|sk|sk+*|hu|hu+*|si|hr) layout=qwertz ;;
    *) layout=qwerty ;;
esac

case "${LC_ALL:-${LC_CTYPE:-${LANG:-}}}" in
    *UTF-8*|*utf8*|*UTF8*|*utf-8*) arrows=(↑ ↓ ← →) ;;
    *) arrows=(Up Down Left Right) ;;
esac
# the name of each place, by scancode (as on a QWERTY keyboard)
KEYS=(- Esc 1 2 3 4 5 6 7 8 9 0 - = Backspace Tab Q W E R T Y U I O P '[' ']' Enter Ctrl
      A S D F G H J K L ';' "'" '`' Shift '\' Z X C V B N M , . / Shift)
KEYS[56]=Alt KEYS[57]=Space KEYS[72]=${arrows[0]} KEYS[80]=${arrows[1]} KEYS[75]=${arrows[2]} KEYS[77]=${arrows[3]}
if [ "$layout" = azerty ]; then
    KEYS[16]=A KEYS[17]=Z KEYS[30]=Q KEYS[39]=M KEYS[44]=W KEYS[50]=, KEYS[51]=';' KEYS[52]=: KEYS[53]='!'
elif [ "$layout" = qwertz ]; then
    KEYS[21]=Z KEYS[44]=Y
fi
key() { printf '%s' "${KEYS[$1]:-key $1}"; }

# the player's Doom controls: their config (Doom takes the first -config given), or Doom's defaults
cfgdir=${XDG_DATA_HOME:-$HOME/.local/share}/chocolate-doom
maincfg=$cfgdir/default.cfg extracfg=$cfgdir/chocolate-doom.cfg
read_cfg_args() {
    local main= extra=
    while [ $# -gt 1 ]; do
        case $1 in
            -config) [ -n "$main" ] || main=$2 ;;
            -extraconfig) [ -n "$extra" ] || extra=$2 ;;
        esac
        shift
    done
    maincfg=${main:-$maincfg} extracfg=${extra:-$extracfg}
}
cfg() {     # cfg FILE NAME DEFAULT
    local v
    v=$(sed -n "s/^$2[[:space:]]\{1,\}\(-\{0,1\}[0-9]\{1,\}\).*/\1/p" "$1" 2>/dev/null | tail -n 1)
    printf '%s' "${v:-$3}"
}
button() { case $1 in 0) printf 'left click' ;; 1) printf 'right click' ;; 2) printf 'middle click' ;;
                      -1) ;; *) printf 'mouse button %d' $(($1 + 1)) ;; esac; }
both() { local b; b=$(button "$2"); printf '%s%s' "$(key "$1")" "${b:+, $b}"; }
row() { local w=$((19 - ${#1})); [ "$w" -gt 0 ] || w=0; printf '    %s%*s %s\n' "$1" "$w" '' "$2" >&2; }

guide() {
    say ""
    case $1 in
    play)
        say "  DOOM MULTIVERSE: you play one timeline at a time; the others wait."
        say ""
        row "$(key 33)"            "split: the world forks; you go on in one of the two"
        row "$(key 16)"            "timelines: arrows choose, Enter goes there, Esc closes"
        row "$(key 46) $(key 46)"  "collapse (press twice): every timeline folds into yours"
        row Tab                    "automap"
        row Esc                    "end; the session is saved"
        say ""
        row "$(key "$(cfg "$maincfg" key_up 72)") $(key "$(cfg "$maincfg" key_down 80)") $(key "$(cfg "$maincfg" key_strafeleft 51)") $(key "$(cfg "$maincfg" key_straferight 52)")" \
                                   "move: forward, back, strafe left, right"
        row "mouse, $(key "$(cfg "$maincfg" key_left 75)") $(key "$(cfg "$maincfg" key_right 77)")" "turn"
        row "$(both "$(cfg "$maincfg" key_fire 29)" "$(cfg "$maincfg" mouseb_fire 0)")" "fire"
        row "$(both "$(cfg "$maincfg" key_use 57)" "$(cfg "$extracfg" mouseb_use -1)")" "open doors, press switches"
        row "$(key "$(cfg "$maincfg" key_speed 54)")" "run (hold)"
        say ""
        say "  Die or leave the level, and the timelines open: go on in another."
        if [ "$layout" = other ]; then
            say "  (Doom reads keys by their place: these are their names on a QWERTY keyboard.)"
        fi ;;
    bot)
        say "  DOOM MULTIVERSE: the bot plays. It splits at doorways (up to 4 timelines),"
        say "  plays 20 seconds in each, and folds them all into one after 3 minutes."
        say ""
        row Tab "automap"
        row Esc "stop; the session is saved" ;;
    replay)
        say "  DOOM MULTIVERSE: replaying $2"
        say ""
        row Tab "automap"
        row Esc "stop" ;;
    esac
    say ""
}

# what the game said: its summary, or why it stopped
report() {     # report LOG STATUS
    if [ "$2" -gt 128 ] && [ "$2" -lt 160 ]; then
        say "The game was stopped (signal $(($2 - 128)))."
    elif [ "$2" -ne 0 ]; then
        say "The game stopped on an error ($2). Its last lines ($1):"
        tail -n 15 "$1" >&2
    else
        grep -E '^(play:|collapse at|mv: )' "$1" | sed 's/^/  /' >&2 || true
    fi
}

case $cmd in
    play|bot)
        name=sessions/$( [ "$cmd" = bot ] && printf 'bot_' )$(date +%Y-%m-%d_%H-%M-%S)
        # the options first: Doom takes the first of each, so they win, and the
        # replay gets them back (the level and the skill must be the same)
        if [ $# -gt 0 ]; then printf '%s\n' "$@" > "$name.args"; else : > "$name.args"; fi
        who=(-mvdemo)
        [ "$cmd" = bot ] && who=(-mvplaybot -mvplaycap 4 -mvplaystint 700 -mvplaycollapse 6000 -mvdemo)
        read_cfg_args "$@"
        guide "$cmd"
        # Doom's own output goes to the log, so that the guide stays on screen
        rc=0
        "$GAME" "$@" "${RUN[@]}" "${who[@]}" -mvplayrec "$name.mvp" -window >"$name.log" 2>&1 || rc=$?
        report "$name.log" "$rc"
        if [ "$rc" -ne 0 ]; then
            rm -f "$name.args" "$name.mvp"      # cut short: nothing to replay (the log stays)
            exit "$rc"
        elif [ -s "$name.mvp" ]; then
            say ""
            say "Saved: $name.mvp   Watch it again: ./play.sh replay $name.mvp   As a video: ./play.sh video $name.mvp"
        else
            rm -f "$name.args" "$name.mvp" "$name.log"
        fi
        ;;
    replay|video|view)
        s=
        if [ $# -gt 0 ] && [ "${1#-}" = "$1" ]; then s=$1; shift; fi
        if [ -z "$s" ]; then s=$(ls -t sessions/*.mvp 2>/dev/null | head -n 1 || true); fi
        [ -n "$s" ] || die "No session yet: play one first (./play.sh), or give its file."
        [ -f "$s" ] || die "No such session: $s"
        saved=()
        if [ -f "${s%.mvp}.args" ]; then mapfile -t saved < "${s%.mvp}.args"; fi
        if [ "$cmd" = view ]; then
            python3 -c 'import numpy' 2>/dev/null || die "The page needs numpy. On Debian or Ubuntu: sudo apt install python3-numpy"
            [ -f "${MAP%.wad}.mesh.json" ] || have zdbsp ||
                die "The page needs zdbsp once, to draw the level in 3D. On Debian or Ubuntu: $APT"
            out=${s%.mvp}.html
            say "Making $out..."
            # the session's replay, without a window, logs where every timeline was
            quiet env SDL_VIDEODRIVER=dummy SDL_AUDIODRIVER=dummy "$GAME" "${saved[@]}" "$@" "${RUN[@]}" \
                -mvplayback "$s" -mvout "$TMP/run" || die "The replay failed (above)."
            python3 tools/export_session.py "$MAP" "$TMP/run" "$s" >"$TMP/session.json" 2>"$LOG" ||
                { tail -n 25 "$LOG" >&2; die "Could not read the session (above)."; }
            quiet python3 tools/build_session.py "$TMP/session.json" "$out" || die "Could not make the page (above)."
            say "Page: $out (one file: it opens from disk, and can be sent as it is)"
            if [ -n "${DISPLAY:-}${WAYLAND_DISPLAY:-}" ] && have xdg-open; then
                xdg-open "$out" >/dev/null 2>&1 &
            fi
        elif [ "$cmd" = replay ]; then
            by=you
            case ${s##*/} in bot_*) by='the bot' ;; esac       # saved before recordings said who played
            if grep -q '^player bot' "$s"; then by='the bot'; fi
            guide replay "$s, played by $by"
            rc=0
            "$GAME" "${saved[@]}" "$@" "${RUN[@]}" -mvdemo -mvplayback "$s" -window >"$TMP/game.log" 2>&1 || rc=$?
            report "$TMP/game.log" "$rc"
            [ "$rc" -eq 0 ] || exit "$rc"
        else
            have ffmpeg || die "A video needs ffmpeg. On Debian or Ubuntu: sudo apt install ffmpeg"
            out=${s%.mvp}.mp4
            say "Making $out (about a minute for every few minutes of play)..."
            SDL_VIDEODRIVER=dummy SDL_AUDIODRIVER=dummy "$GAME" "${saved[@]}" "$@" "${RUN[@]}" \
                -mvplayback "$s" -mvrecord "$out" >/dev/null || die "The video failed (see above)."
            say "Video: $out"
        fi
        ;;
esac
