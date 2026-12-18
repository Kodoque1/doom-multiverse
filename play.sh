#!/usr/bin/env bash
# play.sh - play Doom Multiverse on Freedoom 2's first level, and watch it again.
#
#   ./play.sh                 play, in a window; the session is saved in sessions/
#   ./play.sh replay [FILE]   watch a session again (the last one, if no FILE)
#   ./play.sh video [FILE]    make it a video, FILE.mp4 (needs ffmpeg)
#   ./play.sh bot             watch the bot play (saved in sessions/ too)
#
# Doom options go after the command: ./play.sh play -skill 4 -fullscreen.
# A session keeps its options, so it replays the same.
#
# Keys: Doom's own, plus F split, Q timelines (arrows, Enter), C twice collapse,
# Tab automap, Esc end. Keys go by position, as in Doom: on AZERTY, Q is the A key.
#
# The first time, it builds the game and the map, and says what is missing.
set -eu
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
    play|replay|video|bot) cmd=$1; shift ;;
    help|-h|--help) sed -n '2,15p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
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
fi

if [ "$cmd" != video ] && [ -z "${DISPLAY:-}${WAYLAND_DISPLAY:-}" ]; then
    die "No display: run it from a desktop session (./play.sh video makes a video without one)."
fi

RUN=(-iwad "$IWAD" -file "$MAP" -warp 1 -skill 3 -nosound -nomusic
     -multiverse -mvmode tree -mvmax 32 -mvrun 40000 -mvplay)
mkdir -p sessions

case $cmd in
    play|bot)
        name=sessions/$( [ "$cmd" = bot ] && printf 'bot_' )$(date +%Y-%m-%d_%H-%M-%S)
        # the options first: Doom takes the first of each, so they win, and the
        # replay gets them back (the level and the skill must be the same)
        if [ $# -gt 0 ]; then printf '%s\n' "$@" > "$name.args"; else : > "$name.args"; fi
        who=(-mvdemo)
        [ "$cmd" = bot ] && who=(-mvplaybot -mvplaycap 4 -mvplaystint 700 -mvplaycollapse 6000 -mvdemo)
        "$GAME" "$@" "${RUN[@]}" "${who[@]}" -mvplayrec "$name.mvp" -window || true
        if [ -s "$name.mvp" ]; then
            say ""
            say "Saved: $name.mvp   Watch it again: ./play.sh replay $name.mvp   As a video: ./play.sh video $name.mvp"
        else
            rm -f "$name.args" "$name.mvp"
        fi
        ;;
    replay|video)
        s=
        if [ $# -gt 0 ] && [ "${1#-}" = "$1" ]; then s=$1; shift; fi
        if [ -z "$s" ]; then s=$(ls -t sessions/*.mvp 2>/dev/null | head -n 1 || true); fi
        [ -n "$s" ] || die "No session yet: play one first (./play.sh), or give its file."
        [ -f "$s" ] || die "No such session: $s"
        saved=()
        if [ -f "${s%.mvp}.args" ]; then mapfile -t saved < "${s%.mvp}.args"; fi
        if [ "$cmd" = replay ]; then
            "$GAME" "${saved[@]}" "$@" "${RUN[@]}" -mvdemo -mvplayback "$s" -window || true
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
