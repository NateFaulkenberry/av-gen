#!/bin/bash
# AV Gen pre-release installer for testers and developers (Apple silicon, macOS 26 or newer).
#
#   bash install.sh              the guided installation: AV Gen only, or AV Gen and everything that goes with it.
#                                When AV Gen is here already: a list of what is there, to add to (also: avgen setup)
#   bash install.sh setup [only|everything|add]   the same, with that choice already made
#   bash install.sh assistant    change which assistant AV Gen can use
#   bash install.sh --rehearse   walk through every screen as if nothing were installed; changes nothing
#   bash install.sh check        check an installation
#   bash install.sh update       fetch the newest version if there is one
#   bash install.sh previous     go back to the version before the last update
#   bash install.sh guide        first scene, audio and MIDI, playing live, tips
#   bash install.sh uninstall    choose what to remove; folders go to the Trash
#   bash install.sh --agent      for Claude Code: asks one question at a time (docs/install.md)
#
# Written for the bash 3.2 that every Mac has. Safe to run again: what is already there is kept.
# Everything is inside functions and main runs on the last line, so a download that was cut off does nothing.

set -u
OFFER_GEMINI=1 # 0 leaves Gemini out everywhere here. The .pkg reads this line too (tools/ci/build-pkg.sh).
export LC_CTYPE=en_US.UTF-8

REPO_URL="https://github.com/NateFaulkenberry/av-gen.git"
ISSUES_URL="https://github.com/NateFaulkenberry/av-gen/issues"
RELEASES_PAGE="https://github.com/NateFaulkenberry/av-gen/releases/latest"
RELEASES_URL="${AVGEN_RELEASES_URL:-https://github.com/NateFaulkenberry/av-gen/releases}" # ci.yml puts each passing build here
BLENDER_MCP_REPO="https://projects.blender.org/lab/blender_mcp"
BLENDER_MCP_COMMIT="ff54e4d8f6b09502f2f466189cca0e52b4a91643"
HYTHON="/Applications/Houdini/Current/Frameworks/Houdini.framework/Versions/Current/Resources/bin/hython"
BLACKHOLE="/Library/Audio/Plug-Ins/HAL/BlackHole2ch.driver"
MIN_MACOS=26
MIN_CLT=26
TEAM_ID="QS3SZF6HDB" # the Developer ID team that signs the ready-built app
BLACKHOLE_TEAM_ID="Q5C99V536K" # Existential Audio Inc., who make and sign BlackHole
MIN_CLAUDE="2.1.318" # src/app/claude_accounts.hpp, kMinimumVersion
MIN_AGY="1.6.5" # Antigravity CLI, Google's command-line tool for Gemini
AGY_TEAM_ID="EQHXZ8M8AV" # Google
AGY_FIRST_RUN_LIMIT=30 # seconds
AGY_MANIFEST="https://antigravity-cli-auto-updater-974169037036.us-central1.run.app/manifests/darwin_arm64.json"
NEED_FREE_GB=25
NEED_FREE_ONLY_GB=5
ADOBE_PAGE=https://www.adobe.com/products/substance3d/free-trial-download.html
STEPS=0 # counted once we know what is wanted (choice_step, way_step)

ST="$HOME/.avgen-install"
DIR="${AVGEN_DIR:-$HOME/Developer/av-gen}"
APP="${AVGEN_APP:-/Applications/AV Gen.app}"
if [ -z "${AVGEN_APP:-}" ] && [ ! -e "$APP" ] && { [ -d "$HOME/Applications/AV Gen.app" ] || [ ! -w /Applications ]; }; then APP="$HOME/Applications/AV Gen.app"; fi
SETUP="" # only: AV Gen, with an assistant and BlackHole if wanted | everything: Blender and the rest too
ASSISTANT="" # claude | gemini | both | none
TICKED="" # questions already answered with yes by a tick in the list of what to add
AGREED=0 # 1: the person agreed to the pre-release terms in AV Gen Installer (the .pkg)
WAY=app # app: the ready-built download | build: the code, built on this Mac
PROJECTS="$HOME/Documents/AV Gen"
LAUNCHER="$HOME/.local/bin/avgen"
MODE=person # person | agent
REHEARSE=0
MOTION=1
CMD=install
BRANCH="${AVGEN_BRANCH:-main}"
STEP=0
BUF=""
TTY_IN=""

# ---- drawing --------------------------------------------------------------------------------------------------------

colours() {
    B="" D="" R="" C1="" C2="" C3="" OK="" WARN="" BAD=""
    [ "$MODE" = person ] && [ -t 1 ] && [ -z "${NO_COLOR:-}" ] || return 0
    B=$'\033[1m' D=$'\033[2m' R=$'\033[0m'
    C1=$'\033[38;5;51m' C2=$'\033[38;5;141m' C3=$'\033[38;5;213m'
    OK=$'\033[38;5;84m' WARN=$'\033[38;5;221m' BAD=$'\033[38;5;203m'
}

# In agent mode a step's words are held back and shown only when the step needs somebody.
out() { if [ "$MODE" = agent ]; then BUF="$BUF$1"$'\n'; else printf '%s\n' "$1"; fi; }
flush() { [ -n "$BUF" ] && printf '%s' "$BUF"; BUF=""; }
say() { out "  $1"; }
dim() { out "  $D$1$R"; }
good() { out "  ${OK}✓$R $1"; }
warn() { out "  $WARN!$R $1"; }
bad() { out "  ${BAD}✗$R $1"; }
gap() { [ "$MODE" = agent ] || printf '\n'; }

step() {
    if [ "$MODE" = agent ]; then BUF=""; fi
    if [ $STEPS = 0 ]; then
        if [ "$MODE" = agent ]; then printf '@@STEP %s\n' "$1"; else printf '\n%s%s%s\n\n' "$B" "$1" "$R"; fi
        return
    fi
    STEP=$((STEP + 1))
    if [ "$MODE" = agent ]; then
        printf '@@STEP %s/%s %s\n' "$STEP" "$STEPS" "$1"
        return
    fi
    local i bar=""
    for ((i = 1; i <= STEPS; i++)); do
        if [ $i -le $STEP ]; then bar="${bar}━━"; else bar="${bar}──"; fi
    done
    printf '\n%s%s%s  %s%s/%s%s\n%s%s%s\n\n' "$C2" "$bar" "$R" "$D" "$STEP" "$STEPS" "$R" "$B" "$1" "$R"
}

logo_frame() { # $1 = colour offset
    local t=$1 line i c width=49 text="" ramp n
    ramp=(51 45 39 33 63 99 135 171 207 213 212 211 210 216 222 228 192 156 120 85 50)
    n=${#ramp[@]}
    local art=(
        " █████╗ ██╗   ██╗     ██████╗ ███████╗███╗   ██╗"
        "██╔══██╗██║   ██║    ██╔════╝ ██╔════╝████╗  ██║"
        "███████║██║   ██║    ██║  ███╗█████╗  ██╔██╗ ██║"
        "██╔══██║╚██╗ ██╔╝    ██║   ██║██╔══╝  ██║╚██╗██║"
        "██║  ██║ ╚████╔╝     ╚██████╔╝███████╗██║ ╚████║"
        "╚═╝  ╚═╝  ╚═══╝       ╚═════╝ ╚══════╝╚═╝  ╚═══╝"
    )
    local row=0
    for line in "${art[@]}"; do
        text="$text  "
        for ((i = 0; i < width; i += 3)); do
            c=${ramp[$(((i / 3 + row + t) % n))]}
            text="$text"$'\033[38;5;'"${c}m${line:$i:3}"
        done
        text="$text"$'\033[0m\n'
        row=$((row + 1))
    done
    # A small spectrum under the name; it moves with the colours.
    local bars=(▁ ▂ ▃ ▄ ▅ ▆ ▇ █) h
    text="$text  "
    for ((i = 0; i < 48; i++)); do
        h=$(((i * i + t * (3 + i % 5) + i * 7) % 15))
        [ $h -gt 7 ] && h=$((14 - h))
        c=${ramp[$(((i / 3 + t) % n))]}
        text="$text"$'\033[38;5;'"${c}m${bars[$h]}"
    done
    printf '%s\033[0m\n' "$text"
}

logo() {
    if [ "$MODE" = agent ]; then
        echo "AV GEN · pre-release installer for testing and development"
        return
    fi
    local cols
    cols=$(tput cols 2>/dev/null || echo 80)
    if [ -z "$B" ] || [ "$cols" -lt 54 ]; then
        printf '\n  AV GEN\n'
    else
        printf '\n'
        if [ $MOTION = 1 ]; then
            local f
            printf '\033[?25l'
            for ((f = 0; f < 34; f++)); do
                logo_frame $f
                sleep 0.05
                printf '\033[7A'
            done
        fi
        logo_frame 34
        printf '\033[?25h'
    fi
    printf '\n  %s%s PRE-RELEASE %s  Installer for AV Gen testing and development\n' "$B" $'\033[48;5;213m\033[38;5;16m' "$R"
    [ $REHEARSE = 1 ] && printf '  %sRehearsal: every screen is shown as if nothing were installed. Nothing is changed.%s\n' "$WARN" "$R"
    return 0
}

# ---- asking ---------------------------------------------------------------------------------------------------------

saved() { [ -f "$ST/answers/$1" ] && cat "$ST/answers/$1"; }
save() { mkdir -p "$ST/answers" && printf '%s' "$2" > "$ST/answers/$1"; }

read_line() { IFS= read -r REPLY <&3 || { printf '\n'; stop "The input ended. Run the installer again to carry on."; }; }

# yes_no KEY "Question" default(yes|no) [accept]: 0 for yes. "accept" marks a question only the person may answer, with no default.
yes_no() {
    local key=$1 q=$2 def=$3 kind=${4:-choice} a
    [ "$kind" = accept ] || case " $TICKED " in *" $key "*) return 0 ;; esac
    if [ "$MODE" = agent ]; then
        a=$(saved "$key")
        case "$a" in yes) return 0 ;; no) return 1 ;; esac
        flush
        printf '@@ASK %s (%s)\nquestion: %s\nanswers: yes | no\n' "$key" "$kind" "$q"
        if [ "$kind" = accept ]; then
            echo "rule: show the person ALL the text above and get their own yes. Never answer this for them."
        else
            echo "suggested: $def"
        fi
        echo "then run: $AGAIN --set $key=yes   (or =no)"
        exit 10
    fi
    while :; do
        if [ "$kind" = accept ]; then printf '  %s?%s %s %s[yes/no]%s ' "$C1" "$R" "$q" "$D" "$R"
        elif [ "$def" = yes ]; then printf '  %s?%s %s %s[Y/n]%s ' "$C1" "$R" "$q" "$D" "$R"
        else printf '  %s?%s %s %s[y/N]%s ' "$C1" "$R" "$q" "$D" "$R"; fi
        read_line
        a=$(printf '%s' "$REPLY" | tr '[:upper:]' '[:lower:]')
        [ -z "$a" ] && [ "$kind" != accept ] && a=$def
        case "$a" in
            y | yes) [ "$kind" = accept ] && [ "$a" = y ] && { say "Please type the whole word: yes or no."; continue; }
                save "$key" yes; return 0 ;;
            n | no) save "$key" no; return 1 ;;
            *) say "Please type yes or no." ;;
        esac
    done
}

# choose KEY "Question" default word... -> REPLY, one of the words. The text above it numbers them from 1.
choose() {
    local key=$1 q=$2 def=$3 w n=1 i all="" others=""
    shift 3
    for w in "$@"; do
        all="$all${all:+ | }$w"
        [ "$w" = "$1" ] || others="$others${others:+, }=$w"
    done
    if [ "$MODE" = agent ]; then
        REPLY=$(saved "$key")
        for w in "$@"; do [ "$REPLY" = "$w" ] && return 0; done
        flush
        printf '@@ASK %s (choice)\nquestion: %s\nanswers: %s\nsuggested: %s\nthen run: %s --set %s=%s   (or %s)\n' "$key" "$q" "$all" "$def" "$AGAIN" "$key" "$1" "$others"
        exit 10
    fi
    i=1
    for w in "$@"; do [ "$w" = "$def" ] && n=$i; i=$((i + 1)); done
    while :; do
        printf '  %s?%s %s 1 to %s %s[%s]%s ' "$C1" "$R" "$q" $# "$D" $n "$R"
        read_line
        case "${REPLY:=$n}" in
            [1-9]) if [ "$REPLY" -le $# ]; then REPLY=${!REPLY}; save "$key" "$REPLY"; return 0; fi ;;
        esac
        say "Please type a number from 1 to $#."
    done
}

# ask_text KEY "Question" default -> REPLY
ask_text() {
    if [ "$MODE" = agent ]; then
        REPLY=$(saved "$1")
        [ -n "$REPLY" ] && return 0
        flush
        printf '@@ASK %s (text)\nquestion: %s\nsuggested: %s\nthen run: %s --set %s="..."\n' "$1" "$2" "${3:-none}" "$AGAIN" "$1"
        exit 10
    fi
    printf '  %s?%s %s%s ' "$C1" "$R" "$2" "${3:+ $D[$3]$R}"
    read_line
    [ -z "$REPLY" ] && REPLY=${3:-}
    save "$1" "$REPLY"
}

pause() {
    [ "$MODE" = agent ] && return 0
    printf '  %s%s%s ' "$D" "${1:-Press Return to go on.}" "$R"
    read_line
}

# by_hand KEY "What it is" "command": something only a person can do (a password, a browser sign-in, a system dialog).
by_hand() {
    if [ $REHEARSE = 1 ]; then pretend "$3"; return 0; fi
    if [ "$MODE" = agent ]; then
        flush
        printf '@@PERSON %s\nwhat: %s\nThe person runs this in their own Terminal window:\n\n  %s\n\nWhen they say it is done, run: %s\n' "$1" "$2" "$3" "$AGAIN"
        exit 11
    fi
    bash -c "$3" <&3
}

manual() { # KEY "What to do": a step in another app. In agent mode it is asked once.
    if [ "$MODE" = agent ]; then
        [ $REHEARSE = 0 ] || return 0
        [ -n "$(saved "$1")" ] && return 0
        flush
        printf '@@PERSON %s\nwhat: %s\nWhen they say it is done or skipped, run: %s --set %s=done\n' "$1" "$2" "$AGAIN" "$1"
        exit 11
    fi
    pause "$2 Press Return when done, or to skip."
}

open_page() { # an https page or an app, with the person's yes already given
    if [ $REHEARSE = 1 ]; then pretend "open $1"; return 0; fi
    open "$1" 2>/dev/null || say "Open this yourself: $1"
}

stop() {
    if [ "$MODE" = agent ]; then flush; printf '@@FAIL %s\n' "$1"; else printf '\n  %s✗%s %s\n\n' "$BAD" "$R" "$1"; fi
    exit 1
}

pretend() { dim "would run: $1"; [ "$MODE" = agent ] || sleep 0.3; }

# ---- working --------------------------------------------------------------------------------------------------------

have() { [ $REHEARSE = 1 ] && return 1; command -v "$1" >/dev/null 2>&1; }
app() { [ $REHEARSE = 1 ] && return 1; [ -d "/Applications/$1.app" ] || [ -d "$HOME/Applications/$1.app" ]; }

# job NAME "Label" "shell command": runs it with its output in a log. A person sees a spinner. An agent gets @@WAIT when it
# takes longer than a minute and a half, and the work goes on without it.
job() {
    local name=$1 label=$2 cmd=$3 log="$ST/log/$1.log" p="$ST/jobs/$1" pid rc i
    if [ $REHEARSE = 1 ]; then pretend "$cmd"; good "$label"; return 0; fi
    mkdir -p "$ST/log" "$ST/jobs"
    pid=$(cat "$p.pid" 2>/dev/null || true)
    if [ -z "$pid" ] || [ "$(cat "$p.cmd" 2>/dev/null)" != "$cmd" ] || { [ ! -f "$p.rc" ] && ! kill -0 "$pid" 2>/dev/null; }; then
        rm -f "$p.rc" "$p.pid"
        printf '%s' "$cmd" > "$p.cmd"
        nohup /usr/bin/caffeinate -i /bin/bash -c "( $cmd ); echo \$? > \"$p.rc\"" > "$log" 2>&1 < /dev/null &
        pid=$!
        echo "$pid" > "$p.pid"
    fi
    local spin=(⠋ ⠙ ⠹ ⠸ ⠼ ⠴ ⠦ ⠧ ⠇ ⠏) began=$SECONDS note
    i=0
    while [ ! -f "$p.rc" ]; do
        kill -0 "$pid" 2>/dev/null || { sleep 1; [ -f "$p.rc" ] || echo 1 > "$p.rc"; break; }
        note=$(tail -c 400 "$log" 2>/dev/null | tr '\r' '\n' | /usr/bin/grep -oE '^\[[0-9]+/[0-9]+\]' | tail -1)
        if [ "$MODE" = agent ]; then
            if [ $((SECONDS - began)) -ge 90 ]; then
                printf '@@WAIT %s\n%s is still running%s. It goes on by itself.\nRun again in a few minutes: %s\n' "$name" "$label" "${note:+ $note}" "$AGAIN"
                exit 12
            fi
            sleep 2
        else
            [ -t 1 ] && printf '\r  %s%s%s %s %s%s %dm%02ds%s\033[K' "$C3" "${spin[$((i % 10))]}" "$R" "$label" "$D" "$note" $(((SECONDS - began) / 60)) $(((SECONDS - began) % 60)) "$R"
            sleep 0.2
        fi
        i=$((i + 1))
    done
    rc=$(cat "$p.rc")
    rm -f "$p.rc" "$p.pid" "$p.cmd"
    [ "$MODE" = person ] && [ -t 1 ] && printf '\r\033[K'
    if [ "$rc" = 0 ]; then good "$label"; return 0; fi
    bad "$label did not work. The end of its log:"
    out "$(tail -12 "$log" | cut -c1-180 | sed 's/^/      /')"
    dim "The whole log: $log"
    return 1
}

# Where the app and this script live, for either way of installing.
paths() {
    if [ $WAY = build ]; then BIN="$DIR/build/release/src/avgen" SELF="$DIR/install.sh"; else BIN="$APP/Contents/MacOS/avgen" SELF="$APP/Contents/Resources/install.sh"; fi
}
find_way() { # what is installed here
    if [ -f "$ST/way" ]; then WAY=$(cat "$ST/way"); elif [ -d "$DIR/.git" ] && [ ! -d "$APP" ]; then WAY=build; fi
    paths
}

find_setup() { # what was chosen last time; an installation from before the choice had everything
    find_assistant
    [ $REHEARSE = 0 ] || return 0
    SETUP=$(cat "$ST/setup" 2>/dev/null)
    case "$SETUP" in only | everything) ;; *) SETUP=""; [ -f "$ST/way" ] && SETUP=everything ;; esac
}
find_assistant() { # what was picked last time; before there was a choice it was Claude, or not
    ASSISTANT=$(cat "$ST/assistant" 2>/dev/null)
    case "$ASSISTANT" in claude | gemini | both | none) return 0 ;; esac
    case "$(saved accept_claude)" in yes) ASSISTANT=claude ;; no) ASSISTANT=none ;; *) ASSISTANT="" ;; esac
}
# AV Gen reads answers/assistant when it is first opened, to offer the same one.
keep_assistant() { save assistant "$ASSISTANT"; [ $REHEARSE = 1 ] || printf '%s\n' "$ASSISTANT" > "$ST/assistant"; }
uses() { # claude | gemini: was it picked?
    [ "$1" = claude ] || [ $OFFER_GEMINI = 1 ] || return 1
    [ "$ASSISTANT" = "$1" ] || [ "$ASSISTANT" = both ]
}
without() { # claude | gemini was refused after all
    if [ "$ASSISTANT" = both ]; then
        if [ "$1" = claude ]; then ASSISTANT=gemini; else ASSISTANT=claude; fi
    else ASSISTANT=none; fi
    rm -f "$ST/answers/accept_$1"
    keep_assistant
    [ -z "$(saved add)" ] || save add "$(saved add | tr ',' '\n' | /usr/bin/grep -vx "$1" | tr '\n' ',')none"
}
keep_setup() { [ $REHEARSE = 1 ] || printf '%s\n' "$SETUP" > "$ST/setup"; }
app_has() { # is the app in place made from this commit? It says so itself, however it got there.
    local c
    c=$(plutil -extract revision raw -o - "$APP/Contents/Resources/VERSION.json" 2>/dev/null)
    if [ ${#c} -ge 9 ]; then case "$1" in "$c"*) return 0 ;; *) return 1 ;; esac; fi
    [ "$(cat "$ST/commit" 2>/dev/null)" = "$1" ]
}

brew_env() { [ -x /opt/homebrew/bin/brew ] && eval "$(/opt/homebrew/bin/brew shellenv)"; return 0; }
brew_get() { # KIND(formula|cask) TOKEN "Label"
    local flag=""
    [ "$1" = cask ] && flag="--cask "
    job "brew-$2" "$3" "HOMEBREW_NO_ENV_HINTS=1 /opt/homebrew/bin/brew install $flag$2" && record "$2"
}

has_brew() { [ $REHEARSE = 0 ] && [ -x /opt/homebrew/bin/brew ]; }

# Homebrew's public list gives each app's official download address and its checksum; Homebrew itself is not needed.
fetch_cask() { # TOKEN: shell lines that leave the checked download at $t/f
    cat <<EOF
set -e
t=\$(mktemp -d)
trap 'hdiutil detach "\$t/m" >/dev/null 2>&1 || true; rm -rf "\$t"' EXIT
curl -fsSL --connect-timeout 10 -m 60 --retry 2 https://formulae.brew.sh/api/cask/$1.json -o "\$t/c.json"
u=\$(plutil -extract url raw -o - "\$t/c.json")
s=\$(plutil -extract sha256 raw -o - "\$t/c.json")
curl -fL --connect-timeout 10 --retry 2 "\$u" -o "\$t/f"
[ "\$(shasum -a 256 < "\$t/f" | cut -d' ' -f1)" = "\$s" ] || { echo "The download is damaged: its checksum is wrong."; exit 1; }
EOF
}
get_app() { # TOKEN "App name" "Label": from a disk image into Applications
    if has_brew; then brew_get cask "$1" "$3"; return; fi
    if [ $REHEARSE = 1 ]; then pretend "download $2 from its maker, check it, and put it in Applications"; good "$3"; return 0; fi
    job "get-$1" "$3" "$(fetch_cask "$1")
mkdir \"\$t/m\"
hdiutil attach -quiet -nobrowse -readonly -mountpoint \"\$t/m\" \"\$t/f\"
codesign --verify --strict \"\$t/m/$2.app\"
ditto \"\$t/m/$2.app\" \"/Applications/$2.app\"" && record "$1"
}
get_uv() {
    have uv || [ -x "$HOME/.local/bin/uv" ] && return 0
    if has_brew; then brew_get formula uv "uv, which keeps the connector's Python apart from your system"; return; fi
    job uv "uv, which keeps the connector's Python apart from your system" "curl -LsSf https://astral.sh/uv/install.sh | env UV_NO_MODIFY_PATH=1 sh" && record uv
}
uv_bin() { command -v uv || echo "$HOME/.local/bin/uv"; }

at_least() { # version >= wanted, by numbers
    [ "$(printf '%s\n%s\n' "$2" "$1" | sort -t. -k1,1n -k2,2n -k3,3n | head -1)" = "$2" ]
}

# ---- what this is ------------------------------------------------------------------------------------------------

terms() {
    step "Before we start"
    say "AV Gen makes real-time visuals that follow music, live sound and MIDI. You can build a"
    say "scene by hand, or describe it to an assistant inside the app."
    gap
    say "${B}This is pre-release software.${R}"
    say "• It can be slow, stutter, crash or lose work. Save often and keep copies."
    say "• It is not meant for production, paid work or a show you cannot afford to lose."
    say "• Projects made today may not open the same way in a later version."
    say "• Scenes can flash quickly. Take care if you or your audience are sensitive to flashing light."
    say "• It comes as it is, without warranty."
    say "• You may use it for any creative work, paid or not. You may not give or sell AV Gen itself to others."
    say "  The license: https://github.com/NateFaulkenberry/av-gen/blob/main/LICENSE"
    gap
    say "The installer explains each tool and asks before it installs anything. It may ask for your"
    say "Mac password; macOS asks for that, and nothing shows while you type. You can stop with"
    say "Control-C and run it again later: it carries on from what is already there."
    gap
    if [ $AGREED = 1 ]; then good "You agreed to this in AV Gen Installer."; return 0; fi
    yes_no accept_prerelease "Do you understand this and want to continue?" no accept || { rm -f "$ST/answers/accept_prerelease" "$ST/going"; stop "Nothing was installed."; }
}

# ---- the Mac -----------------------------------------------------------------------------------------------------

row() { # ok(0 good, 1 below minimum, 2 below recommended) "name" "value" "note"
    local pad
    pad=$(printf '%-15s' "$2")
    case $1 in
        0) good "$pad $3" ;;
        2) warn "$pad $3  $D$4$R" ;;
        *) bad "$pad $3  $D$4$R"; BELOW="$BELOW$2, " ;;
    esac
}

machine() {
    step "Checking your Mac"
    BELOW=""
    [ "$(uname -s)" = Darwin ] || stop "This installer is for macOS."
    if [ "$(sysctl -n sysctl.proc_translated 2>/dev/null)" = 1 ]; then
        stop "This Terminal runs under Rosetta. In Finder, choose Get Info on Terminal, untick \"Open using Rosetta\", and start again."
    fi
    [ "$(uname -m)" = arm64 ] || stop "AV Gen needs a Mac with Apple silicon (M2 or newer). This is an Intel Mac."
    [ "$(id -u)" != 0 ] || stop "Please run this as yourself, without sudo."

    local os chip gen mem cpu gpu size free px
    os=$(sw_vers -productVersion)
    chip=$(sysctl -n machdep.cpu.brand_string)
    gen=$(printf '%s' "$chip" | sed -nE 's/.*Apple M([0-9]+).*/\1/p')
    mem=$(($(sysctl -n hw.memsize) / 1073741824))
    cpu=$(sysctl -n hw.ncpu)
    local disp
    disp=$(system_profiler SPDisplaysDataType 2>/dev/null)
    gpu=$(printf '%s' "$disp" | sed -nE 's/.*Total Number of Cores: ([0-9]+).*/\1/p' | head -1)
    px=$(printf '%s' "$disp" | sed -nE 's/.*Resolution: ([0-9]+) x ([0-9]+).*/\2/p' | sort -rn | head -1)
    size=$(diskutil info -plist / | plutil -extract TotalSize raw - 2>/dev/null || echo 0)
    size=$((size / 1000000000))
    free=$(df -k "$HOME" | awk 'NR==2{print int($4/1000000)}')

    if [ "${os%%.*}" -ge $MIN_MACOS ]; then row 0 macOS "$os"; else row 1 macOS "$os" "needs $MIN_MACOS or newer: System Settings > General > Software Update"; fi
    if [ -z "$gen" ] || [ "$gen" -lt 2 ]; then row 1 Chip "$chip" "needs M2 or newer"
    elif [ "$gen" = 2 ] && ! printf '%s' "$chip" | /usr/bin/grep -qE 'Pro|Max|Ultra'; then row 2 Chip "$chip" "works; M2 Pro, M3 Pro or newer recommended"
    else row 0 Chip "$chip"; fi
    if [ "$mem" -lt 16 ]; then row 1 Memory "$mem GB" "needs 16 GB"; elif [ "$mem" -lt 32 ]; then row 2 Memory "$mem GB" "works; 32 GB recommended"; else row 0 Memory "$mem GB"; fi
    if [ -z "$gpu" ]; then row 2 "GPU cores" "unknown" "could not be read; 10 or more needed"
    elif [ "$gpu" -lt 10 ]; then row 1 "GPU cores" "$gpu" "needs 10"; elif [ "$gpu" -lt 16 ]; then row 2 "GPU cores" "$gpu" "works; 16 or more recommended"; else row 0 "GPU cores" "$gpu"; fi
    if [ "$cpu" -lt 8 ]; then row 1 "CPU cores" "$cpu" "needs 8"; elif [ "$cpu" -lt 10 ]; then row 2 "CPU cores" "$cpu" "works; 10 or more recommended"; else row 0 "CPU cores" "$cpu"; fi
    if [ "$size" -lt 480 ]; then row 1 Disk "$size GB" "needs 512 GB"; elif [ "$size" -lt 950 ]; then row 2 Disk "$size GB" "works; 1 TB recommended"; else row 0 Disk "$size GB"; fi
    FREE=$free
    if [ "$free" -lt $NEED_FREE_ONLY_GB ]; then row 1 "Free space" "$free GB" "needs about $NEED_FREE_ONLY_GB GB"
    elif [ "$free" -lt $NEED_FREE_GB ]; then row 2 "Free space" "$free GB" "enough for AV Gen only; the free 3D apps need about $NEED_FREE_GB GB"
    else row 0 "Free space" "$free GB"; fi
    if [ -z "$px" ]; then row 2 Display "unknown" "could not be read; 1080p or more needed"
    elif [ "$px" -lt 1080 ]; then row 1 Display "${px} lines" "needs 1080p"; elif [ "$px" -lt 1440 ]; then row 2 Display "${px} lines" "works; 1440p recommended"; else row 0 Display "${px} lines"; fi
    if ! id -Gn | tr ' ' '\n' | /usr/bin/grep -qx admin; then
        warn "This account is not an administrator. Some steps need one; ask whoever manages this Mac."
    fi
    [ $REHEARSE = 1 ] || curl -fsI -m 15 https://github.com >/dev/null 2>&1 || stop "github.com cannot be reached. Check the internet connection (or a VPN or firewall) and run this again."
    gap
    if [ "${os%%.*}" -lt $MIN_MACOS ] && [ $REHEARSE = 0 ]; then
        stop "AV Gen needs macOS $MIN_MACOS or newer, and this Mac has $os. Update it in System Settings > General > Software Update, then run this again."
    fi
    if [ -n "$BELOW" ]; then
        say "Below the minimum: ${BELOW%, }. AV Gen may not start, or may be too slow to use."
        yes_no below_minimum "Install anyway, at your own risk?" no accept || { rm -f "$ST/answers/below_minimum"; stop "Nothing was installed."; }
    else
        good "This Mac can run AV Gen."
    fi
}

# ---- AV Gen only, or everything ------------------------------------------------------------------------------------------

choice_step() {
    step "What to install"
    say "${B}1  AV Gen only${R}"
    say "   The app. An assistant, and BlackHole, which lets AV Gen hear other apps, are optional extras."
    gap
    say "${B}2  AV Gen and everything else${R}"
    say "   Also the free 3D apps the assistant works with. Each one is explained first, and you can say"
    say "   no to any of them."
    gap
    say "You can start with the first and add to it later: run this installer again."
    gap
    if [ $CHOSEN = 0 ]; then choose setup "Which one?" "${SETUP:-only}" only everything; SETUP=$REPLY; fi
    keep_setup
    if [ $SETUP = only ]; then
        good "AV Gen only"
        STEPS=5 WAY=app
        [ $REHEARSE = 1 ] || echo $WAY > "$ST/way"
        paths
    else
        good "AV Gen and everything else"
        STEPS=9
        if [ -z "$BELOW" ] && [ "$FREE" -lt $NEED_FREE_GB ]; then
            say "This Mac has $FREE GB free, and everything together needs about $NEED_FREE_GB GB."
            yes_no below_minimum "Go on anyway, at your own risk?" no accept || { rm -f "$ST/answers/below_minimum"; stop "Nothing was installed."; }
        fi
    fi
    local n=$STEPS
    STEPS=0
    assistant_choice
    STEPS=$n
    uses claude && STEPS=$((STEPS + 1))
    uses gemini && STEPS=$((STEPS + 1))
    return 0
}

assistant_choice() {
    local def=$ASSISTANT
    step "The assistant"
    say "In AV Gen you can describe a scene, and an assistant builds it. Everything you do by hand works"
    say "without one, and you can change this later: ${B}avgen assistant${R}"
    if [ -z "$def" ]; then if [ "$SETUP" = everything ]; then def=claude; else def=none; fi; fi
    gap
    if [ $OFFER_GEMINI = 1 ]; then
        say "1  ${B}Claude${R}, from Anthropic. It needs a paid Claude plan or an Anthropic Console account."
        say "2  ${B}Gemini${R}, from Google. It needs a Google account: a free one works, and Google limits how much"
        say "   you can use it each week."
        say "3  ${B}Both${R}"
        say "4  ${B}None for now${R}"
        gap
        [ $PICKED_ASSISTANT = 1 ] || choose assistant "Which assistant?" "$def" claude gemini both none
    else
        say "1  ${B}Claude${R}, from Anthropic. It needs a paid Claude plan or an Anthropic Console account."
        say "2  ${B}None for now${R}"
        gap
        case "$def" in gemini) def=none ;; both) def=claude ;; esac
        [ $PICKED_ASSISTANT = 1 ] || choose assistant "Which assistant?" "$def" claude none
    fi
    [ $PICKED_ASSISTANT = 1 ] || ASSISTANT=$REPLY
    keep_assistant
    case "$ASSISTANT" in claude) good Claude ;; gemini) good Gemini ;; both) good "Claude and Gemini" ;; *) good "No assistant for now" ;; esac
}

# ---- ready-built or from the code ---------------------------------------------------------------------------------------

way_step() {
    step "How to install AV Gen"
    say "${B}Ready-built${R} (recommended): downloads the finished app. A few minutes, no other tools."
    say "${B}Build it yourself${R}: for people who want to change AV Gen's code. It adds Apple's developer"
    say "tools, Homebrew, git, CMake and Ninja, and the first build can take an hour or more."
    say "You can start with the first and switch later by running this installer again."
    gap
    if [ $AGREED = 1 ]; then
        good "Ready-built: AV Gen Installer has put the app in place."
        WAY=app
        [ $REHEARSE = 1 ] || echo $WAY > "$ST/way"
        paths
        return 0
    fi
    local d=no
    find_way
    [ $WAY = build ] && [ $REHEARSE = 0 ] && d=yes
    if yes_no build_self "Do you want to build AV Gen from its code?" $d; then WAY=build STEPS=12; else WAY=app; fi
    if [ $WAY = build ] && pmset -g batt 2>/dev/null | /usr/bin/grep -q "'Battery Power'"; then warn "You are on battery. Plug in before the build."; fi
    [ $REHEARSE = 1 ] || echo $WAY > "$ST/way"
    paths
}

# ---- the tools a build needs ---------------------------------------------------------------------------------------

clt_version() { pkgutil --pkg-info=com.apple.pkg.CLTools_Executables 2>/dev/null | awk '/^version:/{print $2}'; }
clt_ok() {
    [ $REHEARSE = 1 ] && return 1
    xcode-select -p >/dev/null 2>&1 && /usr/bin/xcrun --find clang++ >/dev/null 2>&1 || return 1
    local v
    v=$(/usr/bin/xcrun --sdk macosx --show-sdk-version 2>/dev/null)
    [ "${v%%.*}" -ge $MIN_CLT ] 2>/dev/null
}

# Some Macs that were upgraded over the years keep an old, half-empty folder of C++ headers in Apple's tools, and it hides
# the good one. Compile one line; when that fails, see whether naming the good folder helps. Sets CXX_FIX: that
# folder, for CPLUS_INCLUDE_PATH, which reaches the libraries that ignore CMake's flags too.
CXX_FIX=""
compiles() { printf '#include <cstddef>\n#include <expected>\nint main() {}\n' | /usr/bin/c++ -std=c++23 "$@" -x c++ -fsyntax-only - >/dev/null 2>&1; }
compiler_ok() {
    CXX_FIX=""
    [ $REHEARSE = 1 ] && return 0
    compiles && return 0
    local h
    h="$(/usr/bin/xcrun --sdk macosx --show-sdk-path)/usr/include/c++/v1"
    CPLUS_INCLUDE_PATH="$h" compiles || return 1
    CXX_FIX="$h"
}

tools() {
    step "Tools AV Gen is built with (required)"
    say "You get AV Gen's source code and your Mac turns it into an app. That takes free tools:"
    say "• ${B}Apple Command Line Tools${R}: Apple's compiler, and git, which downloads the code."
    say "• ${B}Homebrew${R}: installs and updates the other tools."
    say "• ${B}CMake and Ninja${R}: run the build."
    gap
    if clt_ok; then good "Apple Command Line Tools, with git"; else
        if [ $REHEARSE = 0 ] && xcode-select -p >/dev/null 2>&1; then
            warn "Apple's tools are here but too old, or not set up."
            say "Open System Settings > General > Software Update and install the Command Line Tools update."
            say "If none is offered: https://developer.apple.com/download/all (search for Command Line Tools)."
            say "If you use Xcode, update it and open it once so it finishes setting up."
            stop "Update Apple's tools, then run this again."
        fi
        yes_no tools_apple "Install Apple's Command Line Tools now? A window from Apple opens." yes || stop "AV Gen cannot be built without them."
        if [ "$MODE" = agent ]; then
            xcode-select --install >/dev/null 2>&1
            by_hand apple_tools "Click Install in the window Apple opened and wait for it to finish (about 5 to 20 minutes). If no window opened, use this command." "xcode-select --install"
        fi
        if [ $REHEARSE = 1 ]; then pretend "xcode-select --install"; else
            xcode-select --install >/dev/null 2>&1
            say "Click Install in Apple's window. This can take 5 to 20 minutes; I carry on by myself."
            local waited=0
            until clt_ok; do
                sleep 5
                waited=$((waited + 5))
                [ $waited -lt 3600 ] || stop "Apple's tools have not arrived after an hour. Run this again when they have."
            done
        fi
        good "Apple Command Line Tools, with git"
    fi
    if ! compiler_ok; then
        say "Apple's compiler is here but cannot compile C++, so the build would fail. Reinstalling it helps:"
        say "  sudo mv /Library/Developer/CommandLineTools ~/.Trash/ && xcode-select --install"
        stop "Reinstall Apple's Command Line Tools, then run this again."
    fi
    [ -z "$CXX_FIX" ] || dim "Old headers were found in Apple's tools; the build goes around them."
    [ $REHEARSE = 1 ] || brew_env
    if have brew; then good "Homebrew"; else
        yes_no tools_brew "Install Homebrew now? It asks for your Mac password." yes || stop "This installer needs Homebrew for the other tools."
        record homebrew
        say "Type your Mac password when it asks (nothing shows while you type), then press Return to go on."
        say "You can ignore the \"Next steps\" it prints at the end: this installer does them."
        gap
        by_hand homebrew "Install Homebrew (it asks for the Mac password)." '/bin/bash -c "$(curl -fsSL https://raw.githubusercontent.com/Homebrew/install/HEAD/install.sh)"'
        [ $REHEARSE = 1 ] || brew_env
        [ $REHEARSE = 1 ] || have brew || stop "Homebrew is not there yet. Read its last lines above, then run this again."
        if [ $REHEARSE = 0 ] && ! /usr/bin/grep -qs 'brew shellenv' "$HOME/.zprofile"; then
            printf '\neval "$(/opt/homebrew/bin/brew shellenv)" # AV Gen installer\n' >> "$HOME/.zprofile" # Homebrew's own "next step"
        fi
        good "Homebrew"
    fi
    local t
    for t in cmake ninja gh; do
        if have $t; then good "$t"; else brew_get formula $t "$t" || stop "$t is needed. Run this again to retry."; fi
    done
    if [ $REHEARSE = 0 ] && ! at_least "$(cmake --version | awk 'NR==1{print $3}')" 3.28; then
        job cmake-up "a newer cmake" "/opt/homebrew/bin/brew upgrade cmake" || stop "AV Gen needs CMake 3.28 or newer."
    fi
}

# ---- GitHub --------------------------------------------------------------------------------------------------------

github() {
    step "GitHub"
    say "AV Gen's code is public, so downloading and updating it needs no account."
    say "Signing in lets you report problems and comment."
    gap
    if [ $REHEARSE = 0 ] && gh auth status >/dev/null 2>&1; then good "Signed in to GitHub"
    elif yes_no github_login "Sign in to GitHub now? A free account is enough; your browser opens." yes; then
        by_hand github_login "Sign in to GitHub in the browser." "gh auth login --hostname github.com --git-protocol https --web"
        if [ $REHEARSE = 1 ] || gh auth status >/dev/null 2>&1; then good "Signed in to GitHub"; else warn "Not signed in. You can do it later with: gh auth login"; fi
    else say "Skipped. Later: gh auth login"; fi

    if [ $REHEARSE = 1 ] || [ -z "$(git config --global user.name)" ] || [ -z "$(git config --global user.email)" ]; then
        if yes_no git_identity "Will you change the code for yourself? Git then needs a name and email to keep your changes." no; then
            ask_text git_name "Your name:" ""
            local n=$REPLY
            ask_text git_email "Your email (GitHub can give you a private one: github.com/settings/emails):" ""
            if [ -n "$n" ] && [ -n "$REPLY" ] && [ $REHEARSE = 0 ]; then
                git config --global user.name "$n"
                git config --global user.email "$REPLY"
            fi
            good "Git knows who you are"
        fi
    fi
    if app "GitHub Desktop"; then good "GitHub Desktop"
    elif yes_no app_github_desktop "Install GitHub Desktop? Optional: see code changes without typing commands." no; then brew_get cask github "GitHub Desktop"; fi
    if app "Visual Studio Code"; then good "Visual Studio Code"
    elif yes_no app_vscode "Install Visual Studio Code? Optional, for developers: a code editor." no; then brew_get cask visual-studio-code "Visual Studio Code"; fi
}

# ---- Claude --------------------------------------------------------------------------------------------------------

claude_bin() {
    [ $REHEARSE = 1 ] && return 1
    command -v claude 2>/dev/null || { [ -x "$HOME/.local/bin/claude" ] && echo "$HOME/.local/bin/claude"; }
}

claude_step() {
    step "Claude"
    say "You describe a scene and Claude builds it: the scene, the 3D models, how it follows the music."
    say "It needs a paid Claude plan (Pro, Max, Ultra, Team or Enterprise) or an Anthropic Console"
    say "account. The free plan does not include it. Large scenes can use a lot of your allowance."
    gap
    say "${B}What Claude can see and do inside AV Gen${R}"
    say "• ${B}Leaves your Mac:${R} your messages, notes and attached files, pictures of your scene, and"
    say "  any file Claude reads are sent to Anthropic, under the terms of your Claude account."
    say "• ${B}Folders it can read:${R} your project and Documents/AV Gen."
    say "  You can add or remove folders in Settings > Claude > Readable folders."
    say "  Passwords, keys and Claude's own sign-in folder stay closed."
    say "• ${B}Changes it makes:${R} it edits the open project and writes 3D files into that project."
    say "  It has no general file editing and no Terminal. Undo works, but keep copies."
    say "• ${B}Scripts:${R} it writes and runs scripts in Blender and Houdini, closed off from your other"
    say "  files and the internet. If you have Substance 3D Painter, it runs with fixed steps instead,"
    say "  without that wall."
    say "• ${B}The web:${R} it can search and read web pages, and download pictures, models and textures"
    say "  from them into your project. A page can contain text that tries to mislead it, so check"
    say "  results and don't leave private files in the folders above."
    say "• It makes mistakes, and it can work for a long time and use your allowance while you are away."
    gap
    if ! yes_no accept_claude "Do you accept these risks and want to use Claude in AV Gen?" no accept; then
        say "Fine. AV Gen works without it. If you change your mind: avgen assistant"
        without claude
        return
    fi
    if [ -z "$(claude_bin)" ]; then
        job claude "Claude Code" "curl -fsSL https://claude.ai/install.sh | bash" || { warn "Go on without it for now. Later: https://code.claude.com/docs/en/setup"; return; }
        record claude
    fi
    local c v
    c=$(claude_bin)
    if [ -n "$c" ]; then
        v=$("$c" --version 2>/dev/null | awk '{print $1}')
        if ! at_least "${v:-0}" $MIN_CLAUDE; then job claude-up "a newer Claude Code (AV Gen needs $MIN_CLAUDE)" "\"$c\" update"; fi
        good "Claude Code ${v:-}"
    fi
    if [ "$SETUP" != everything ] || [ $CMD != install ] || [ -n "$TICKED" ]; then :; # the sign-in that counts is the one in the app
    elif [ $REHEARSE = 0 ] && "$c" auth status >/dev/null 2>&1; then good "Claude Code is signed in"
    elif yes_no claude_login "Sign in to Claude Code now? Your browser opens." yes; then
        by_hand claude_login "Sign in to Claude in the browser." "\"${c:-claude}\" auth login"
    fi
    warn "AV Gen keeps its own sign-in, separate from the one in Terminal. You sign in inside the app:"
    say "  Settings > Claude > Accounts."
}

# ---- Gemini -------------------------------------------------------------------------------------------------------------

agy_bin() {
    [ $REHEARSE = 1 ] && return 1
    if [ -x "$HOME/.local/bin/agy" ]; then echo "$HOME/.local/bin/agy"; else command -v agy 2>/dev/null; fi
}
agy_version() { agy_is_googles && "$(agy_bin)" --version 2>/dev/null | /usr/bin/grep -oE '[0-9]+\.[0-9]+\.[0-9]+' | head -1; }
agy_signed_in() { agy_is_googles && "$(agy_bin)" login --status >/dev/null 2>&1; } # it prints the person's e-mail address: never show or keep it
# Nothing of an agy is started before this says yes. A yes is kept while the file stays as it is: it takes a second.
AGY_GOOD=""
agy_is_googles() {
    local now
    now="$(agy_bin) $(/usr/bin/stat -Lf '%i %z %Fm %Fc' "$(agy_bin)" 2>/dev/null)"
    [ "$now" != "$AGY_GOOD" ] || return 0
    codesign --verify --strict "$(agy_bin)" >/dev/null 2>&1 && codesign -dvv "$(agy_bin)" 2>&1 | grep -qx "TeamIdentifier=$AGY_TEAM_ID" && AGY_GOOD=$now
}
agy_other() { [ $REHEARSE = 0 ] && [ -n "$(agy_bin)" ] && ! agy_is_googles; }
# agy writes files of its own when it is first started, and AV Gen later runs it where it can't write them. So it is started once
# here, signed in: /config reaches no model, the folder is empty, and what it answers is dropped. GeminiAccount does the same.
agy_first_run() {
    [ ! -e "$HOME/.gemini/antigravity-cli/installation_id" ] || return 0
    local d p i rc=1
    agy_is_googles && d=$(mktemp -d) || return 1
    ( cd "$d" && AGY_CLI_DISABLE_AUTO_UPDATE=1 exec "$(agy_bin)" --no-server --output-format json -p /config </dev/null >/dev/null 2>&1 ) & p=$!
    for ((i = 0; i < AGY_FIRST_RUN_LIMIT * 5; i++)); do kill -0 $p 2>/dev/null || break; sleep 0.2; done
    if kill -0 $p 2>/dev/null; then kill -9 $p 2>/dev/null; wait $p 2>/dev/null; else wait $p; rc=$?; fi
    rm -rf "$d"
    return $rc
}
agy_ready() {
    good "Signed in to Google"
    [ $REHEARSE = 1 ] && return
    agy_first_run || { warn "Antigravity CLI could not set itself up. Run agy once in Terminal and quit it. AV Gen tries again too."; [ "$MODE" = agent ] && flush; }
}
# Google's own script does the same, and then changes your shell's settings. This leaves those alone.
get_agy() {
    job agy "$1" "set -e
t=\$(mktemp -d); trap 'rm -rf \"\$t\"' EXIT
curl -fsSL --connect-timeout 10 -m 60 --retry 2 '$AGY_MANIFEST' -o \"\$t/m.json\"
u=\$(plutil -extract url raw -o - \"\$t/m.json\"); s=\$(plutil -extract sha512 raw -o - \"\$t/m.json\")
case \"\$u\" in https://*) ;; *) echo 'The address of the download is not a safe one.'; exit 1 ;; esac
curl -fL --connect-timeout 10 --retry 2 \"\$u\" -o \"\$t/a.tar.gz\"
[ \"\$(shasum -a 512 < \"\$t/a.tar.gz\" | cut -d' ' -f1)\" = \"\$s\" ] || { echo 'The download is damaged: its checksum is wrong.'; exit 1; }
tar -xzf \"\$t/a.tar.gz\" -C \"\$t\" antigravity
codesign --verify --strict \"\$t/antigravity\"
codesign -dvv \"\$t/antigravity\" 2>&1 | grep -qx 'TeamIdentifier=$AGY_TEAM_ID' || { echo 'It is not signed by Google.'; exit 1; }
mkdir -p \"$HOME/.local/bin\"; chmod 755 \"\$t/antigravity\"
cp \"\$t/antigravity\" \"$HOME/.local/bin/.agy.new\"; mv \"$HOME/.local/bin/.agy.new\" \"$HOME/.local/bin/agy\""
}

# Read against Google's pages (antigravity.google/terms, /docs/faq, /docs/plans) on 2026-12-30. noticeText() in
# src/app/gemini_account.cpp says the same in Studio: change both.
gemini_step() {
    step "Gemini"
    say "You describe a scene and Gemini builds it: the scene, the 3D models, how it follows the music."
    say "It works through Antigravity CLI (agy), Google's command-line tool, with your Google account. You"
    say "must be 18 or older, in a country where Google offers it. A free account works. Personal plans"
    say "have usage limits, and large scenes can use a lot of them. A work or school account works only if"
    say "its administrator has set Antigravity up."
    gap
    say "${B}What Gemini can see and do inside AV Gen${R}"
    say "• ${B}Leaves your Mac:${R} your messages, notes and attached files, pictures of your scene, and"
    say "  any file Gemini reads are sent to Google, under its Antigravity terms, which you accept by using"
    say "  it: antigravity.google/terms"
    say "• ${B}What Google may do with it:${R} on personal plans, free or paid, Google says it uses this to"
    say "  improve its products and AI, and that its staff and contractors may view it. On Workspace and"
    say "  Team plans, Google says it doesn't use it to train its AI unless that has been changed."
    say "  Google keeps this until you ask it to delete it. Google asks you not to submit"
    say "  anything confidential."
    say "• ${B}Turning that off:${R} run ${B}agy${R} in Terminal, type /config and switch off Enable Telemetry. Google"
    say "  still uses your data to run the service, handle feedback and keep it safe. Google doesn't say"
    say "  whether people can still view it."
    say "• ${B}Folders it can read:${R} your project and Documents/AV Gen."
    say "  You can add or remove folders in Settings > Gemini > Readable folders."
    say "  Passwords, keys and sign-in folders stay closed."
    say "• ${B}Changes it makes:${R} it edits the open project. Undo works, but keep copies."
    say "• ${B}Scripts:${R} it writes and runs scripts in Blender and Houdini, closed off from your other files"
    say "  and the internet. If you have Substance 3D Painter, it runs with fixed steps instead, without"
    say "  that wall."
    say "• ${B}The web:${R} it can search the web, read public web pages, and download pictures, models and"
    say "  textures into your project. The address of a page it opens goes to that site. A page can contain"
    say "  text that tries to mislead it, so check results and don't leave private files in the folders above."
    say "• It makes mistakes, and it can work for a long time and use your allowance while you are away."
    gap
    if ! yes_no accept_gemini "Do you accept these risks and want to use Gemini in AV Gen?" no accept; then
        say "Fine. AV Gen works without it. If you change your mind: avgen assistant"
        without gemini
        return
    fi
    if agy_other; then
        warn "The Antigravity CLI on this Mac is not signed by Google, so it is not used: $(agy_bin)"
        say "Delete it, then run: avgen assistant"
        [ "$MODE" = agent ] && flush
        return
    fi
    if [ -z "$(agy_bin)" ]; then
        get_agy "Antigravity CLI" || { warn "Go on without it for now. Try again later: avgen assistant"; [ "$MODE" = agent ] && flush; return; }
        record gemini
    elif ! at_least "$(agy_version)" $MIN_AGY; then
        get_agy "a newer Antigravity CLI (AV Gen needs $MIN_AGY)" || { warn "The older one stays for now."; [ "$MODE" = agent ] && flush; }
    fi
    [ $REHEARSE = 1 ] || good "Antigravity CLI $(agy_version)"
    if [ $REHEARSE = 0 ] && agy_signed_in; then agy_ready
    elif yes_no gemini_login "Sign in to Google for Gemini now? Your browser opens." yes; then
        by_hand gemini_login "Sign in to Google in the browser." "\"$(agy_bin || echo agy)\" login"
        if [ $REHEARSE = 1 ] || agy_signed_in; then agy_ready; else warn "Not signed in yet. Later: agy login"; fi
    else say "Later: agy login"; fi
}
assistant_steps() {
    if uses claude; then claude_step; fi
    if uses gemini; then gemini_step; fi
}

# ---- Blender -------------------------------------------------------------------------------------------------------

blender_step() {
    step "Blender (optional, recommended, free)"
    say "The assistant uses Blender to make 3D models for your scenes. Without it, scenes use AV Gen's own"
    say "shapes and models you already have. About 1 GB."
    gap
    if app Blender; then good "Blender"
    elif yes_no app_blender "Install Blender?" yes; then get_app blender Blender "Blender" || return
    else say "Skipped."; return; fi

    if [ $REHEARSE = 1 ] || [ ! -f "$HOME/.avgen-install/blender-opened" ]; then
        say "macOS checks a new app the first time it opens, so Blender must be opened once. Click Open"
        say "if macOS asks. In Blender's welcome window, press Continue. Then quit Blender."
        if yes_no blender_open "Open Blender now?" yes; then
            open_page /Applications/Blender.app
            manual blender_opened "Get past Blender's welcome window and quit it."
            [ $REHEARSE = 1 ] || touch "$HOME/.avgen-install/blender-opened"
        fi
    fi
    gap
    say "${B}Blender MCP${R} is the connector the assistant uses to talk to Blender, made by Blender Lab."
    say "AV Gen's agents need it; people don't. It runs only while an agent is working."
    if have blender-mcp || { [ $REHEARSE = 0 ] && [ -x "$HOME/.local/bin/blender-mcp" ]; }; then good "Blender MCP"
    elif yes_no blender_mcp "Install the Blender connector?" yes; then
        # Its site gives the files over git only; dulwich is a git client that does not need Apple's tools.
        get_uv && job blender-mcp "Blender MCP" "set -e
t=\$(mktemp -d); trap 'rm -rf \"\$t\"' EXIT
u=\"$(uv_bin)\"; g='tool run --python 3.12 --from dulwich==0.24.10 dulwich'
\"\$u\" \$g clone '$BLENDER_MCP_REPO.git' \"\$t/c\"
cd \"\$t/c\"; \"\$u\" \$g checkout $BLENDER_MCP_COMMIT
\"\$u\" tool install --force --python 3.12 ./mcp" && record blender-mcp
        dim "AV Gen finds it by itself. Nothing has to be set in Blender."
    fi
    uses claude || return 0
    dim "Only if you also want Claude to control a Blender window you have open (outside AV Gen):"
    dim "Blender > Settings > Get Extensions > Repositories, add https://lab.blender.org/, install MCP."
}

# ---- Houdini -------------------------------------------------------------------------------------------------------

houdini_step() {
    step "Houdini Apprentice (optional, free)"
    say "The assistant can use Houdini for complex shapes: crystals, broken stone, simulations."
    say "Apprentice is SideFX's free edition. It is for ${B}non-commercial work only${R} and needs a free"
    say "SideFX account. Its licence renews every month, online. It takes several GB."
    gap
    if [ $REHEARSE = 0 ] && [ -x "$HYTHON" ]; then good "Houdini"
    elif yes_no app_houdini "Set up Houdini Apprentice? SideFX's site opens; it only downloads after you sign in." no; then
        open_page "https://www.sidefx.com/download/"
        record houdini
        say "1. Create a free SideFX account, or sign in, and download the ${B}Houdini Launcher${R} for macOS."
        say "2. Open the Launcher and sign in. Install the current production build."
        say "   Keep the suggested folder (/Applications/Houdini), so AV Gen can find it."
        say "3. Open Houdini once. Leave \"Install my free Houdini Apprentice license\" selected and"
        say "   click Next. When Houdini's window opens, you can quit it."
        manual houdini_done "Follow the three steps."
        [ $REHEARSE = 1 ] || [ -x "$HYTHON" ] || { warn "Houdini is not in its usual place yet. AV Gen picks it up when it is."; return; }
    else say "Skipped."; return; fi
    if [ $REHEARSE = 0 ]; then
        if job houdini-licence "Houdini's licence" "\"$HYTHON\" -c 'import hou; print(hou.licenseCategory())'"; then :; else
            say "Open Houdini once and let it install the Apprentice licence, then run: bash install.sh check"
        fi
    fi
}

# ---- extras --------------------------------------------------------------------------------------------------------

blackhole_waits() { # installed, but macOS has not loaded it yet
    [ $REHEARSE = 0 ] && [ -d "$BLACKHOLE" ] &&
        ! system_profiler SPAudioDataType 2>/dev/null | /usr/bin/grep -q BlackHole
}

# Its maker's own package, on this Mac under a name only this person can write to. What is checked is the file that is opened.
get_blackhole() {
    local p="$ST/BlackHole2ch.pkg"
    [ $REHEARSE = 1 ] || chmod 700 "$ST"
    job get-blackhole "BlackHole's installer" "$(fetch_cask blackhole-2ch)
rm -f \"$p\"; mv \"\$t/f\" \"$p\"
no() { rm -f \"$p\"; echo \"\$1\"; exit 1; }
[ \"\$(shasum -a 256 < \"$p\" | cut -d' ' -f1)\" = \"\$s\" ] || no 'The download is damaged: its checksum is wrong.'
pkgutil --check-signature \"$p\" > \"\$t/sig\" || no 'BlackHole is not signed.'
grep -q 'Status: signed by a developer certificate issued by Apple for distribution' \"\$t/sig\" && grep -q '1. Developer ID Installer: .*($BLACKHOLE_TEAM_ID)' \"\$t/sig\" || no 'BlackHole is not signed by its maker.'"
}

blackhole_ask() { # default(yes|no)
    say "${B}BlackHole${R} (free) lets AV Gen hear what other apps on this Mac play: Logic, Spotify, a browser."
    say "Without it AV Gen can use a microphone, an audio interface, or an audio file. It asks for your"
    say "Mac password and may need a restart."
    if [ $REHEARSE = 0 ] && [ -d "$BLACKHOLE" ]; then good "BlackHole 2ch"
    elif yes_no blackhole "Install BlackHole 2ch?" $1; then
        record blackhole
        if [ $SETUP = everything ] && has_brew; then by_hand blackhole "Install BlackHole (it asks for the Mac password)." "/opt/homebrew/bin/brew install --cask blackhole-2ch"
        elif get_blackhole; then
            by_hand blackhole "Install BlackHole (it asks for the Mac password)." "sudo installer -pkg \"$ST/BlackHole2ch.pkg\" -target /"
        fi
        [ $REHEARSE = 1 ] || [ -d "$BLACKHOLE" ] || { warn "BlackHole is not there yet. Run this again to retry."; [ "$MODE" = agent ] && flush; }
    fi
    if blackhole_waits; then warn "BlackHole works after you restart your Mac. Finish the installer first."; fi
}

only_extras() {
    step "Sound from other apps (optional)"
    blackhole_ask no
}

extras() {
    step "Optional extras"
    blackhole_ask yes
    [ $WAY = build ] && build_extras
    gap
    say "${B}Movement from video${R} (NVIDIA's GEM-X, about 9 GB) turns a video of a person into movement for a"
    say "3D character. It runs on this Mac. It has licences from NVIDIA and Meta that you must read and"
    say "agree to yourself, so AV Gen installs it from its own window:"
    say "Settings > Claude > Filmed takes > Install."
    pause
}

build_extras() {
    gap
    say "${B}ffmpeg${R} (free) adds more video formats. AV Gen already writes ProRes, H.264 and HEVC."
    if have ffmpeg; then good "ffmpeg"; elif yes_no ffmpeg "Install ffmpeg?" no; then brew_get formula ffmpeg "ffmpeg"; fi
    gap
    say "${B}Denoiser${R} (Intel Open Image Denoise, free, about 51 MB) cleans up path-traced pictures."
    yes_no denoiser "Include it in the build?" yes
    gap
    say "${B}Beat finder${R} (Beat This!, MIT licence) finds beats and bars in songs more accurately. AV Gen has"
    say "its own without it. It downloads PyTorch to prepare the model: a few GB, and it needs Apple's"
    say "full Xcode."
    if [ $REHEARSE = 1 ] || /usr/bin/xcrun --find coremlcompiler >/dev/null 2>&1; then
        yes_no beat_this "Add it after the build?" no
    else dim "Skipped: only Apple's Command Line Tools are here, and this needs Xcode."; fi
}

# ---- the app ------------------------------------------------------------------------------------------------------

jobs_wanted() { # about 2 GB of memory for each compiler
    local n m
    [ -n "${AVGEN_JOBS:-}" ] && { echo "$AVGEN_JOBS"; return; }
    n=$(sysctl -n hw.ncpu)
    m=$(($(sysctl -n hw.memsize) / 1073741824 / 2))
    [ "$m" -lt "$n" ] && n=$m
    [ "$n" -gt 2 ] && n=$((n - 1))
    echo "$n"
}

configure_and_build() {
    local den=AUTO fix=""
    compiler_ok
    [ -z "$CXX_FIX" ] || fix="export CPLUS_INCLUDE_PATH='$CXX_FIX'; "
    [ "$(saved denoiser)" = yes ] && den=ON
    if [ $REHEARSE = 0 ] && [ -x "$DIR/build/release/src/avgen" ] && [ -z "$(git -C "$DIR" status --porcelain --untracked-files=no)" ] &&
        [ "$(cat "$ST/built" 2>/dev/null)" = "$(git -C "$DIR" rev-parse HEAD) $den" ]; then good "AV Gen is built"; return 0; fi
    job configure "Download the libraries and prepare the build" \
        "${fix}cd \"$DIR\" && cmake --preset release -DAVGEN_BUILD_TESTS=OFF -DAVGEN_PATHTRACE_DENOISE=$den" || return 1
    job build "Build AV Gen" "${fix}cd \"$DIR\" && nice cmake --build --preset release --target avgen -j $(jobs_wanted)" || return 1
    [ $REHEARSE = 1 ] || echo "$(git -C "$DIR" rev-parse HEAD) $den" > "$ST/built"
}

build_step() {
    step "Download and build AV Gen"
    say "The code goes to ${B}$DIR${R}."
    say "The first build can take a long time, and your Mac will be busy and warm. You can keep using"
    say "it. Later updates are much quicker."
    gap
    if [ $REHEARSE = 0 ] && [ -e "$DIR" ] && [ ! -d "$DIR/.git" ]; then
        stop "$DIR exists but is not a copy of AV Gen. Move it away, or choose another place: AVGEN_DIR=/some/folder bash install.sh"
    fi
    if [ $REHEARSE = 0 ] && [ -d "$DIR/.git" ]; then good "The code is already here"
    else
        yes_no build_now "Download and build now?" yes || stop "Stopped before the download. Run this again when you are ready."
        job clone "Download the code" "mkdir -p \"$(dirname "$DIR")\" && git clone --filter=blob:none --branch \"$BRANCH\" \"$REPO_URL\" \"$DIR\"" ||
            stop "The download failed. If $DIR was left half done, move it to the Trash and run this again."
    fi
    if ! configure_and_build; then
        say "Things that often help:"
        say "• Run the installer again: a dropped download is the usual cause, and it carries on."
        say "• Check for updates to Apple's tools in System Settings > General > Software Update."
        say "• Out of space? AV Gen and its libraries take about 3 GB."
        stop "The build did not finish. If it fails again, report it with the log: https://github.com/NateFaulkenberry/av-gen/issues"
    fi
}

# ---- set up -------------------------------------------------------------------------------------------------------

# The ready-built app. latest.json names the newest version, its archive, its size and its checksum. The archive is taken from
# that version's own release, so a publish in between cannot mix two. While no version has a release of its own, the preview has it.
newest() { # reads it into N_VERSION N_FILE N_SHA N_COMMIT N_DATE N_SIZE N_OS, and where it is into N_BASE N_NEWS
    local m="$ST/latest.json" k rc=0
    rm -f "$m"
    curl -fsSL --connect-timeout 10 --retry 2 -m 60 "$RELEASES_URL/latest/download/latest.json" -o "$m" 2>/dev/null || rc=$?
    [ $rc != 0 ] || [ -s "$m" ] || rc=22 # macOS's curl can end well without a file
    N_BASE=""
    case $rc in
    0) ;;
    22 | 37) # not there
        N_BASE="$RELEASES_URL/download/preview"
        curl -fsSL --connect-timeout 10 --retry 2 -m 60 "$N_BASE/preview.json" -o "$m" 2>/dev/null || return 1 ;;
    *) return 1 ;;
    esac
    [ -s "$m" ] || return 1
    for k in version file sha256 commit date size minMacOS; do plutil -extract $k raw -o - "$m" >/dev/null 2>&1 || return 1; done
    N_FILE=$(plutil -extract file raw -o - "$m") N_SHA=$(plutil -extract sha256 raw -o - "$m") N_COMMIT=$(plutil -extract commit raw -o - "$m")
    N_DATE=$(plutil -extract date raw -o - "$m") N_SIZE=$(plutil -extract size raw -o - "$m") N_OS=$(plutil -extract minMacOS raw -o - "$m")
    N_VERSION=$(plutil -extract version raw -o - "$m")
    case "$N_VERSION" in *[!0-9.]* | *.*.*.* | .* | *.) return 1 ;; *.*.*) ;; *) return 1 ;; esac
    case "$N_FILE$N_SHA$N_COMMIT$N_SIZE" in *[!A-Za-z0-9._-]*) return 1 ;; esac
    N_NEWS=preview
    [ -n "$N_BASE" ] || N_BASE="$RELEASES_URL/download/v$N_VERSION" N_NEWS="v$N_VERSION"
}
newer_out() { # is the published version higher than the one in place? One that was taken back can leave a lower one there.
    local v
    app_has "$N_COMMIT" && return 1
    v=$(plutil -extract engine raw -o - "$APP/Contents/Resources/VERSION.json" 2>/dev/null)
    v=${v%%+*}
    [ -z "$v" ] || ! at_least "$v" "$N_VERSION"
}
put_app() { # the new app takes the old one's place; the old one waits in $ST/previous
    if [ -d "$APP" ] && [ ! -w "$APP" ]; then stop "This account may not replace $APP. Ask an administrator of this Mac to open the newest AV Gen Installer: $RELEASES_PAGE"; fi
    if pgrep -x avgen >/dev/null; then stop "AV Gen is running. Save, quit it, and run this again."; fi
    local notarized="spctl --assess --type execute \"\$n\"
[ \"\$(codesign -dvv \"\$n\" 2>&1 | sed -n 's/^TeamIdentifier=//p')\" = $TEAM_ID ] || { echo 'This app was not signed by AV Gen.'; exit 1; }"
    case "$RELEASES_URL" in file://*) notarized=true ;; esac # a tester's own local build has no Apple signature
    job download "Download AV Gen ($((N_SIZE / 1000000)) MB)" "set -e
w=\"$ST/new\"; n=\"\$w/AV Gen.app\"; rm -rf \"\$w\"; mkdir -p \"\$w\" \"$(dirname "$APP")\"
curl -fL --retry 3 \"$N_BASE/$N_FILE\" -o \"\$w/a.zip\"
[ \"\$(shasum -a 256 < \"\$w/a.zip\" | cut -d' ' -f1)\" = \"$N_SHA\" ] || { echo 'The download is damaged: its checksum is wrong.'; exit 1; }
ditto -x -k \"\$w/a.zip\" \"\$w\"
codesign --verify --deep --strict \"\$n\"
$notarized
\"\$n/Contents/MacOS/avgen\" --version
if [ -d \"$APP\" ]; then
  rm -rf \"$ST/previous\"; mkdir -p \"$ST/previous\"
  mv \"$APP\" \"$ST/previous/AV Gen.app\" || { echo 'macOS did not let Terminal replace the app. System Settings > Privacy & Security > App Management: turn Terminal on, then try again.'; exit 1; }
fi
mv \"\$n\" \"$APP\"; rm -rf \"\$w\"
printf '%s' $N_COMMIT > \"$ST/commit\""
}

download_step() {
    step "Download AV Gen"
    if [ $REHEARSE = 1 ]; then pretend "download the newest AV Gen, check it, and put it in $APP"; good "AV Gen"; return; fi
    if [ -e "$APP" ] && [ ! -x "$BIN" ]; then stop "$APP exists but is not AV Gen. Move it away and run this again."; fi
    if ! newest; then
        [ -x "$BIN" ] && { warn "The newest version could not be looked up. The one you have stays."; return; }
        [ $SETUP = everything ] || stop "AV Gen cannot be downloaded right now. Check the internet connection and run this again. Still stuck: $ISSUES_URL"
        stop "The ready-built app cannot be downloaded right now. Check the internet connection and try again, or run this again and choose to build it. Still stuck: $ISSUES_URL"
    fi
    if [ -x "$BIN" ] && ! newer_out; then good "AV Gen is here and up to date"; return; fi
    at_least "$(sw_vers -productVersion)" "$N_OS" || stop "This version needs macOS $N_OS or newer."
    put_app || stop "The download did not finish. Run the installer again. If it keeps failing: $ISSUES_URL"
    good "In $APP"
}

make_command() { # the avgen command
    local start=""
    mkdir -p "$(dirname "$LAUNCHER")"
    if [ -e "$LAUNCHER" ] && ! /usr/bin/grep -qs 'AV Gen launcher' "$LAUNCHER"; then
        warn "$LAUNCHER already exists and is not ours. It was left alone."
    else
        [ $WAY = app ] && start="[ \$# = 0 ] && exec open \"$APP\""
        cat > "$LAUNCHER" <<EOF
#!/bin/bash
# AV Gen launcher, written by install.sh
export PATH="\$HOME/.local/bin:/opt/homebrew/bin:\$PATH"
case "\${1:-}" in setup | assistant | update | previous | check | guide | uninstall) exec bash "$SELF" "\$@" ;; esac
$start
exec "$BIN" "\$@"
EOF
        chmod +x "$LAUNCHER"
        good "The command: avgen"
    fi
    case ":$PATH:" in *":$HOME/.local/bin:"*) ;; *)
        /usr/bin/grep -qs '.local/bin' "$HOME/.zprofile" || printf '\nexport PATH="$HOME/.local/bin:$PATH" # AV Gen installer\n' >> "$HOME/.zprofile"
        dim "New Terminal windows will know the command." ;;
    esac
}

setup_step() {
    step "Setting things up"
    if [ $REHEARSE = 1 ]; then
        pretend "make $PROJECTS for your projects"
        pretend "write $LAUNCHER"
    else
        mkdir -p "$PROJECTS"
        good "Your projects go in Documents/AV Gen"
        make_command
    fi
    [ $WAY = app ] && return 0 # it is in Applications like any other app
    [ $REHEARSE = 1 ] || { printf '#!/bin/bash\nexec "%s"\n' "$LAUNCHER" > "$ST/start.command"; chmod +x "$ST/start.command"; }
    if yes_no desktop_icon "Put an \"AV Gen\" icon on your Desktop? Double-click it to start the app." yes; then
        if [ $REHEARSE = 1 ]; then pretend "write ~/Desktop/AV Gen.command"; else
            printf '#!/bin/bash\n# AV Gen launcher, written by install.sh\nexec "%s"\n' "$LAUNCHER" > "$HOME/Desktop/AV Gen.command"
            chmod +x "$HOME/Desktop/AV Gen.command"
        fi
        good "AV Gen.command on your Desktop"
    fi
    if [ $WAY = build ] && [ "$(saved beat_this)" = yes ] && [ $REHEARSE = 0 ] && [ ! -f "$DIR/models/beat_this/beat_this_model.json" ]; then
        job beat-this "The beat finder" "cd \"$DIR\" && python3 tools/models/fetch_beat_this.py" || warn "AV Gen uses its own beat finder instead."
    fi
}

# ---- check --------------------------------------------------------------------------------------------------------

PROBLEMS=0
probe() { # required(1|0) "name" "fix" command...
    local need=$1 name=$2 fix=$3
    shift 3
    if [ $REHEARSE = 1 ]; then good "$name"; return 0; fi
    if "$@" >/dev/null 2>&1; then good "$name"; return 0; fi
    if [ "$need" = 1 ]; then bad "$name: $fix"; PROBLEMS=$((PROBLEMS + 1)); else warn "$name: $fix"; fi
}
agy_new_enough() { at_least "$(agy_version)" $MIN_AGY; }
claude_new_enough() { at_least "$("$(claude_bin)" --version 2>/dev/null | awk '{print $1}')" $MIN_CLAUDE; }
# AV Gen's sandbox reads the connector's Python from its first line, so that has to name it.
connector_ok() { head -1 "$HOME/.local/bin/blender-mcp" | /usr/bin/grep -q '^#!/.*python'; }
draws() { # one real picture of the built-in scene, without a window
    rm -f "$ST/first.png"
    "$BIN" --headless --frames 10 --capture "$ST/first.png" > "$ST/log/first-picture.log" 2>&1
    [ -s "$ST/first.png" ]
}

check_all() {
    PROBLEMS=0
    mkdir -p "$ST/log"
    probe 1 "AV Gen starts" "run bash install.sh again" "$BIN" --version
    if [ -z "${AVGEN_NO_PICTURE:-}" ]; then # a machine without a usable GPU, such as a virtual one
        say "Drawing a first picture. The graphics code is prepared now, so this can take a few minutes."
        probe 1 "AV Gen draws a picture" "see $ST/log/first-picture.log" draws
    fi
    probe 1 "The avgen command" "run bash install.sh again" test -x "$LAUNCHER"
    [ $WAY = build ] || probe 1 "Everything the app needs is inside it" "run bash install.sh again" "$BIN" --check-install
    check_assistant
    check_apps
}

wanted() { [ "$SETUP" != only ] || ours "$1"; } # after "AV Gen only", tools we never added are not looked for
check_assistant() {
    if uses claude && [ $REHEARSE = 0 ] && [ -z "$(claude_bin)" ]; then warn "Claude Code is not here yet. Run: avgen assistant"
    elif uses claude; then probe 0 "Claude Code is new enough" "run: claude update" claude_new_enough; fi
    if uses gemini; then
        if [ $REHEARSE = 0 ] && [ -z "$(agy_bin)" ]; then warn "Antigravity CLI is not here yet. Run: avgen assistant"; return 0; fi
        if agy_other; then warn "Antigravity CLI is not signed by Google, so AV Gen does not use it. Delete it, then run: avgen assistant"; return 0; fi
        probe 0 "Antigravity CLI is new enough" "run: avgen assistant" agy_new_enough
        probe 0 "Signed in to Google" "run: agy login" agy_signed_in
    fi
}
check_apps() {
    if [ $REHEARSE = 1 ] && [ "$SETUP" = only ] && [ -z "$TICKED" ]; then return 0; fi
    if { wanted blender || wanted blender-mcp; } && { app Blender || [ $REHEARSE = 1 ]; }; then
        probe 0 "Blender runs for the agents" "open Blender once, then run this check again" /Applications/Blender.app/Contents/MacOS/Blender --background --factory-startup --version
        probe 0 "The Blender connector" "run bash install.sh again and say yes to it" connector_ok
    fi
    if wanted houdini && [ $REHEARSE = 0 ] && [ -x "$HYTHON" ]; then
        probe 0 "Houdini has a licence" "open Houdini once and install the Apprentice licence" "$HYTHON" -c 'import hou; hou.licenseCategory()'
    fi
}

check_step() {
    step "Checking the result"
    check_all
    gap
    if blackhole_waits; then warn "Restart your Mac before you use BlackHole for sound."; fi
    if [ $PROBLEMS = 0 ]; then good "${B}AV Gen is ready.${R}"; else stop "$PROBLEMS thing(s) above must be fixed first. Then run: bash install.sh check"; fi
}

adobe_step() {
    step "Adobe Substance 3D (optional, paid)"
    say "Nothing is installed here, and AV Gen works fully without these. If you have them, the assistant can use:"
    say "• ${B}Substance 3D Designer${R}: repeating materials such as stone, wood or worn metal, and Adobe's"
    say "  ready-made ones."
    say "• ${B}Substance 3D Painter${R}: wear, dirt and paint that follow the shape of one particular model."
    say "• ${B}Substance 3D Sampler${R}: turns your photo of a real surface into a material."
    say "${B}Why you might want them:${R} richer, more realistic surfaces on close-up models. Without them it"
    say "makes materials in Blender or in AV Gen itself."
    say "They have their own Substance 3D plan: a normal Creative Cloud plan does not include them. Adobe"
    say "offers a free trial that becomes a paid plan if you don't cancel. Read the terms on their page."
    say "Install them in Applications, open each one once and sign in. AV Gen then finds them by itself."
    gap
    if yes_no adobe_page "Open Adobe's Substance 3D trial page in your browser?" no; then open_page "$ADOBE_PAGE"
    else say "The page, for later: $ADOBE_PAGE"; fi
}

# ---- after ------------------------------------------------------------------------------------------------------------

where() { case "$APP" in /Applications/*) echo "your Applications folder" ;; *) echo "$(dirname "$APP")" ;; esac; }
only_first_run() {
    gap
    say "${B}Start AV Gen${R}   open ${B}AV Gen${R} in $(where), or type ${B}avgen${R} in a new Terminal window."
    say "${B}Update it${R}      avgen update        ${B}Check it${R}  avgen check        ${B}Help${R}  avgen guide"
    dim "Remove it: avgen uninstall"
    gap
    say "${B}The first time you open it${R}"
    say "1. ${B}Microphone:${R} macOS asks when AV Gen first listens. Choose Allow, even for BlackHole or an"
    say "   interface. Missed it? System Settings > Privacy & Security > Microphone, turn AV Gen on, restart it."
    say "2. ${B}The first minutes are slow.${R} Each new scene stutters while its graphics code is prepared."
    if uses claude; then say "3. ${B}Claude:${R} press Cmd+, for Settings, choose Claude, then Accounts, add an account and sign in."; fi
    if [ -d "$BLACKHOLE" ] || { [ $REHEARSE = 1 ] && [ "$(saved blackhole)" = yes ]; }; then
        gap
        say "${B}Hearing other apps through BlackHole${R}"
        blackhole_routing
    fi
    gap
    say "${B}Adding the rest later${R}"
    say "Type ${B}avgen setup${R} in a new Terminal window, or open AV Gen Installer again: you see what is here and"
    say "tick what to add. AV Gen itself stays as it is."
    uses claude || uses gemini || say "The assistant in AV Gen needs Claude Code or Antigravity CLI. Neither is set up yet. Both are in the same list."
}

blackhole_routing() {
    say "• ${B}Any app on this Mac:${R} open Audio MIDI Setup, press +, choose Create Multi-Output Device, and"
    say "  tick your speakers first, then BlackHole 2ch. Turn on Drift Correction for BlackHole. Set the"
    say "  Mac's sound output to the Multi-Output Device, and pick BlackHole 2ch in AV Gen."
    say "  The volume keys do not work on a Multi-Output Device: use the app's volume or your speakers'."
    say "• ${B}Logic Pro:${R} in Logic Pro > Settings > Audio > Devices, set Output Device to the Multi-Output"
    say "  Device, and pick BlackHole 2ch in AV Gen."
}

first_run() {
    if [ "$SETUP" = only ]; then only_first_run; return 0; fi
    gap
    if [ $WAY = app ]; then say "${B}Start AV Gen${R}   open ${B}AV Gen${R} in $(where), or type ${B}avgen${R} in a new Terminal window."
    else say "${B}Start AV Gen${R}   double-click ${B}AV Gen${R} on the Desktop, or type ${B}avgen${R} in a new Terminal window."; fi
    say "${B}Update it${R}      avgen update        ${B}Check it${R}  avgen check        ${B}Help${R}  avgen guide"
    dim "Remove it: avgen uninstall"
    [ $WAY = app ] || dim "Keep the Terminal window open while AV Gen runs: closing it closes the app."
    gap
    say "${B}The first time you open it${R}"
    if uses claude; then
    say "1. ${B}Claude:${R} press Cmd+, for Settings, choose Claude, then Accounts, add an account and sign in."
    say "2. ${B}Readable folders,${R} on the same page: Claude can read Documents/AV Gen. Add a folder if you"
    say "   want it to use your songs or pictures from there."
    fi
    say "• ${B}Microphone:${R} macOS asks when AV Gen first listens. Choose Allow, even for BlackHole or an"
    if [ $WAY = app ]; then
        say "   interface. Missed it? System Settings > Privacy & Security > Microphone, turn AV Gen on, restart it."
    else
        say "   interface. The question names ${B}Terminal${R}, because Terminal started AV Gen."
        say "   Missed it? System Settings > Privacy & Security > Microphone, turn Terminal on, restart AV Gen."
    fi
    say "• ${B}The first minutes are slow.${R} Each new scene stutters while its graphics code is prepared."
}

guide() {
    out ""
    out "  ${B}${C1}Your first scene${R}"
    if ! uses claude && ! uses gemini; then
        say "File > New Project > An empty world. Then open View > World Builder, choose a recipe and press"
        say "${B}Generate World${R}. The Help menu explains how to connect parts of it to sound."
    else
    say "File > New Project > An empty world, open ${B}Create${R} (Cmd+2) and paste this:"
    out ""
    cat_prompt
    if [ "$MODE" = person ] && [ $CMD = install ] && [ $REHEARSE = 0 ]; then
        prompt_text | pbcopy 2>/dev/null && { out ""; good "Copied, ready to paste. (avgen guide shows it again.)"; }
    fi
    fi
    page
    out ""
    out "  ${B}${C1}Sound into AV Gen${R}"
    say "Press the arrow beside ${B}Perform${R} (top of the window) and choose ${B}Show setup${R}. Under Live Sonic"
    say "Input tick ${B}Enabled${R}, pick the Audio input, and watch its meter move."
    say "• ${B}Microphone or audio interface:${R} pick it by name. Any Core Audio input works."
    if [ "$SETUP" != only ] || [ -d "$BLACKHOLE" ]; then blackhole_routing
    else say "• ${B}Sound from other apps${R} needs BlackHole (free): type ${B}avgen setup${R} and say yes to it."; fi
    page
    out ""
    out "  ${B}${C1}MIDI into AV Gen${R}"
    say "• ${B}Keyboard, pads or knobs:${R} plug it in and pick it in Show setup under MIDI input."
    say "• ${B}Logic Pro:${R} no Audio MIDI Setup needed; Logic has its own virtual output."
    say "  Tempo: open your project in Logic, choose File > Project Settings > Synchronization > MIDI. In"
    say "  an empty row under Destination pick ${B}Logic Pro Virtual Out${R}, tick ${B}Clock${R}, leave the delay at 0."
    say "  Notes: add an External MIDI track and choose Logic Pro Virtual Out as its MIDI destination."
    say "  In AV Gen: under MIDI input pick Logic Pro Virtual Out."
    say "• ${B}Any knob to any control:${R} View > MIDI, choose a destination, press Learn, move the knob, Assign."
    page
    out ""
    out "  ${B}${C1}Playing live${R}"
    if uses claude || uses gemini; then say "1. Save the project (Cmd+S). Let the assistant finish its work first."; else say "1. Save the project (Cmd+S)."; fi
    say "2. In ${B}Show setup${R}: check that sound and MIDI arrive, and under Projection choose the Display your"
    say "   projector or second screen is on. Tick Fullscreen for the whole screen."
    say "3. Press ${B}Perform${R} (Cmd+Shift+L) and confirm ${B}Go live${R}. You get your set list, controls and levels."
    say "4. Press ${B}Start projection${R}. The audience sees only the picture; your controls stay on your screen."
    say "5. Play. ${B}Next${R} and ${B}Previous${R} change scenes when your set list has more than one."
    say "6. Press ${B}Stop projection${R}, then ${B}Leave Perform${R}."
    say "Only one screen? Leave Fullscreen off and the picture opens in a window you can move."
    say "The first time, play the whole show once at home. A scene's first run stutters; later ones are smoother."
    page
    out ""
    out "  ${B}${C1}Tips${R}"
    if uses claude || uses gemini; then
        say "• Say what you want to feel and see, then what each sound or key should move. Ask for one thing"
        say "  at a time, look at the result, and mark on the picture what should change."
    fi
    say "• Stuttering? Show setup > Live quality: Auto, or a lower one. Close other heavy apps."
    say "• Nothing moves? Check the meter in Show setup, then the microphone permission."
    say "• Before a show: plug in power, close other apps, and turn on a Focus so no notifications appear."
    say "• Found a problem? https://github.com/NateFaulkenberry/av-gen/issues. Say what you did, what"
    say "  happened, your Mac, and what \`avgen --version\` prints."
    uses claude || return 0
    out ""
    out "  ${B}${C1}Letting Claude keep AV Gen up to date${R}"
    say "In Terminal, type ${B}claude${R} and tell it what you want:"
    say "  \"Run avgen update. If there is a new version, tell me in plain words what changed and ask"
    say "   me before you install it. Tell me when it is ready.\""
    say "Quit AV Gen first."
    [ $WAY = build ] && say "If you changed the code yourself, the update stops and tells you."
    dim "You can also do it without Claude: avgen update"
}

page() { [ $CMD = install ] || return 0; gap; pause "Press Return for the next page."; }

cat_prompt() {
    local l
    while IFS= read -r l; do out "    $C3$l$R"; done <<EOF
$(prompt_text)
EOF
}

prompt_text() {
    cat <<'EOF'
Make a simple live scene that runs smoothly on this Mac. No imported models, and do not use
Blender or Houdini.

A night landscape of dark glass hills that fills the whole frame to the horizon, with soft mist
between them and a sky of slow colour. The camera drifts forward gently and never stops.

Live audio input:
- Bass makes the hills glow from inside, slowly up and down.
- Hits send one ripple of light outward across the ground.
- Highs make small sparks in the mist.
With no sound, the scene still moves calmly.

MIDI, any channel and any device:
- Notes C2 to B5: each key lights a different hill. Low notes are deep blue, high notes are
  warm gold. Harder is brighter, and the light fades after the key is released.
- Mod wheel (CC 1): the amount of mist.

Keep it under 12 ms a frame at 1080p. Then test it with quiet, normal and loud input and with
short notes, and show me a picture of each.
EOF
}

finish() {
    [ $REHEARSE = 1 ] || rm -f "$ST/going"
    first_run
    if [ $SETUP = only ]; then
        gap
        say "MIDI, playing live and more tips: ${B}avgen guide${R}"
    else
        page
        guide
    fi
    gap
    if [ "$MODE" = agent ]; then
        flush
        echo "@@DONE Show the person the text above. Ask whether to start AV Gen; they start it themselves, the way the text says."
        [ $SETUP = everything ] || echo "To add more later, when the person asks for it: run $AGAIN again. It lists what is here."
        return
    fi
    if yes_no run_now "Open AV Gen now?" yes; then
        if [ $REHEARSE = 1 ]; then pretend "open AV Gen"; elif [ $WAY = app ]; then open "$APP"; else open -a Terminal "$HOME/.avgen-install/start.command" 2>/dev/null || say "Type: avgen"; fi
    fi
    printf '\n  %sHave fun, and tell us what breaks.%s\n\n' "$C3" "$R"
}

# ---- update, remove ---------------------------------------------------------------------------------------------------

update() {
    find_way
    if [ $WAY = build ]; then update_build; else update_app; fi
}

ask_update() { # "Update now?", asked again each time
    rm -f "$ST/answers/update_now"
    [ -n "${SET_UPDATE:-}" ] && save update_now "$SET_UPDATE"
    yes_no update_now "Update now?" yes
}

update_app() {
    [ -x "$BIN" ] || stop "AV Gen is not at $APP. Run the installer first."
    newest || stop "The update could not be looked up. Check the internet connection."
    local old
    old=$(plutil -extract revision raw -o - "$APP/Contents/Resources/VERSION.json" 2>/dev/null || cat "$ST/commit" 2>/dev/null)
    if ! newer_out; then good "AV Gen is up to date."; flush; return; fi
    [ "$(cat "$ST/held-back" 2>/dev/null)" != "$N_VERSION" ] || warn "$N_VERSION is the version you went back from."
    say "There is a new version, $N_VERSION, from $N_DATE ($((N_SIZE / 1000000)) MB)."
    say "What changed: https://github.com/NateFaulkenberry/av-gen/releases/tag/$N_NEWS"
    at_least "$(sw_vers -productVersion)" "$N_OS" || stop "It needs macOS $N_OS or newer. The version you have stays."
    ask_update || return 0
    put_app || stop "The download did not finish. The version you have is unchanged."
    check_all
    if [ $PROBLEMS != 0 ]; then
        rm -rf "$ST/failed"
        mv "$APP" "$ST/failed" && mv "$ST/previous/AV Gen.app" "$APP" && printf '%s' "$old" > "$ST/commit"
        rm -rf "$ST/failed"
        stop "The new version did not work on this Mac, so the one you had is back. Please tell us: $ISSUES_URL"
    fi
    good "AV Gen is updated."
    flush
}

version_of() { plutil -extract engine raw -o - "$1/Contents/Resources/VERSION.json" 2>/dev/null; }

go_back() { # the version before, for when the new one does not start. AV Gen offers the same by itself (src/app/updates/going_back.cpp)
    find_way
    [ $WAY = app ] || stop "You built this copy, so its versions are in $DIR: git log shows them."
    local kept="$ST/previous/AV Gen.app" now before
    before=$(version_of "$kept")
    [ -n "$before" ] || stop "No version from before is kept on this Mac."
    now=$(version_of "$APP")
    say "You have AV Gen ${now:-(unknown)}. The version kept from before is $before."
    dim "Your projects are not changed. One that you saved with the newer version may hold things the older one does not know: save it as a copy."
    rm -f "$ST/answers/go_back"
    [ -z "${SET_BACK:-}" ] || save go_back "$SET_BACK"
    yes_no go_back "Go back to $before?" yes || return 0
    if pgrep -x avgen >/dev/null; then stop "AV Gen is running. Save, quit it, and run this again."; fi
    codesign --verify --deep --strict "$kept" 2>/dev/null || stop "The kept version is damaged. Download AV Gen again: $RELEASES_PAGE"
    [ ! -e "$APP" ] || [ -w "$APP" ] || stop "This account may not replace $APP. Ask an administrator of this Mac."
    rm -rf "$ST/newer"
    [ ! -e "$APP" ] || mv "$APP" "$ST/newer" || stop "macOS did not let Terminal replace the app. System Settings > Privacy & Security > App Management: turn Terminal on, then try again."
    if ! mv "$kept" "$APP"; then
        [ ! -e "$ST/newer" ] || mv "$ST/newer" "$APP"
        stop "The version before could not be put back. Nothing was changed."
    fi
    [ ! -e "$ST/newer" ] || mv "$ST/newer" "$kept"
    # That version is not offered again; the next one is.
    if [ -n "$now" ] && ! at_least "$before" "${now%%+*}"; then printf '%s\n' "$now" > "$ST/held-back"; else rm -f "$ST/held-back"; fi
    rm -f "$ST/starting"
    plutil -extract revision raw -o - "$APP/Contents/Resources/VERSION.json" > "$ST/commit" 2>/dev/null
    good "AV Gen $before is back."
    flush
}

update_build() {
    [ -d "$DIR/.git" ] || stop "AV Gen is not at $DIR. Run the installer first."
    cd "$DIR" || exit 1
    brew_env
    local b behind before
    b=$(git rev-parse --abbrev-ref HEAD)
    git fetch -q origin "$b" || stop "The update could not be fetched. Check the internet connection."
    behind=$(git rev-list --count "HEAD..origin/$b")
    if [ "$behind" = 0 ] && [ ! -f "$ST/rebuild" ]; then good "AV Gen is up to date."; flush; return; fi
    if [ "$behind" != 0 ]; then
        say "$behind change(s) to fetch. The newest:"
        out "$(git log --format='    • %s' -8 "HEAD..origin/$b" | cut -c1-110)"
        [ -z "$(git status --porcelain --untracked-files=no)" ] || stop "You changed files in $DIR. Commit them or put them back first; nothing was touched."
        ask_update || return 0
    fi
    if pgrep -x avgen >/dev/null; then stop "AV Gen is running. Save, quit it, and run the update again."; fi
    before=$(git rev-parse HEAD)
    mkdir -p "$ST"
    touch "$ST/rebuild"
    [ "$behind" = 0 ] || git merge -q --ff-only "origin/$b" || stop "Your copy has changes of its own, so it cannot be moved forward. Ask for help with: git status"
    configure_and_build || stop "The new version did not build. To go back: cd \"$DIR\" && git reset --keep $before, then run the update again."
    rm -f "$ST/rebuild"
    check_all
    [ $PROBLEMS = 0 ] || stop "The new version was built but the check found a problem."
    good "AV Gen is updated."
    flush
}

# ---- uninstall --------------------------------------------------------------------------------------------------------

record() { [ $REHEARSE = 1 ] && return 0; mkdir -p "$ST/installed" && touch "$ST/installed/$1"; }
ours() { [ -f "$ST/installed/$1" ]; }

to_trash() { # a file or folder; it can be put back from the Trash
    [ -e "$1" ] || [ -L "$1" ] || return 0
    if [ $REHEARSE = 1 ]; then pretend "move $1 to the Trash"; return 0; fi
    if /usr/bin/trash "$1" 2>/dev/null; then return 0; fi
    local to n=1
    to="$HOME/.Trash/$(basename "$1") $(date +%Y-%m-%d-%H%M%S)"
    while [ -e "$to" ]; do n=$((n + 1)); to="${to% ($((n - 1)))} ($n)"; done
    mv "$1" "$to"
}

brewed() { [ -x /opt/homebrew/bin/brew ] && /opt/homebrew/bin/brew list "$1" "$2" >/dev/null 2>&1; }

IDS=() NAMES=() NOTES=() TICKS=()
item() { # id ticked(1|0) "Name" "note"
    IDS+=("$1"); TICKS+=("$2"); NAMES+=("$3"); NOTES+=("$4")
}
not_ours() { [ "$SETUP" = only ] && ! ours "$1"; } # after "AV Gen only", tools we never added are not looked for
tool_item() { # id "Name" kind token [path when it was installed without Homebrew]
    not_ours "$1" && return 0
    brewed "--$3" "$4" || { [ -n "${5:-}" ] && [ -e "$5" ]; } || return 0
    if ours "$1"; then item "$1" 1 "$2" ""; else item "$1" 0 "$2" "was here before AV Gen"; fi
}

take_reader() { plutil -extract claude.agents.filmReader raw -o - "$HOME/Library/Application Support/avgen/avgen/settings.json" 2>/dev/null; }

find_items() {
    local note mine caches f
    [ -x "$APP/Contents/MacOS/avgen" ] && item app-ready 1 "AV Gen" "$(du -sh "$APP" 2>/dev/null | cut -f1 | tr -d ' ')"
    if [ -d "$DIR/.git" ]; then
        note="$(du -sh "$DIR" 2>/dev/null | cut -f1 | tr -d ' ')"
        mine=1
        if [ -n "$(git -C "$DIR" status --porcelain --untracked-files=no 2>/dev/null)" ] || [ -n "$(git -C "$DIR" log --branches --not --remotes --oneline -1 2>/dev/null)" ]; then
            mine=0
            note="$note, HAS CODE CHANGES OF YOURS that are nowhere else"
        fi
        item app $mine "AV Gen's code and the app built from it" "$note"
    fi
    [ -e "$LAUNCHER" ] || [ -e "$HOME/Desktop/AV Gen.command" ] && item starters 1 "The avgen command and the Desktop icon" ""
    [ -d "$HOME/Library/Application Support/avgen" ] && item settings 1 "AV Gen's settings, chats and Claude sign-in" ""
    caches="$(getconf DARWIN_USER_CACHE_DIR)com.avgen.avgen"
    [ -d "$caches" ] || [ -d "$HOME/Library/Caches/avgen" ] || [ -d "$HOME/Library/Caches/avgen-models" ] && item caches 1 "AV Gen's caches" "made again when needed"
    f=$(take_reader)
    [ -n "$f" ] && [ -f "$f/INSTALLED" ] && item takes 1 "Movement from video (GEM-X)" "$(du -sh "$f" 2>/dev/null | cut -f1 | tr -d ' ')"
    if [ -e "$HOME/.local/bin/blender-mcp" ] && ! not_ours blender-mcp; then
        if ours blender-mcp; then item blender-mcp 1 "The Blender connector" ""; else item blender-mcp 0 "The Blender connector" "was here before AV Gen"; fi
    fi
    tool_item blackhole "BlackHole (asks for your password)" cask blackhole-2ch "$BLACKHOLE"
    tool_item blender "Blender" cask blender /Applications/Blender.app
    wanted houdini && [ -d /Applications/Houdini ] && item houdini 0 "Houdini" "its own Launcher removes it; I show you how"
    tool_item github "GitHub Desktop" cask github
    tool_item visual-studio-code "Visual Studio Code" cask visual-studio-code
    if [ -x "$HOME/.local/bin/agy" ] && ! not_ours gemini; then
        if ours gemini; then item gemini 1 "Antigravity CLI, for Gemini" "its settings in ~/.gemini stay"; else item gemini 0 "Antigravity CLI, for Gemini" "was here before AV Gen"; fi
    fi
    if [ -L "$HOME/.local/bin/claude" ] && ! not_ours claude; then
        if ours claude; then item claude 1 "Claude Code" "your chats in ~/.claude stay"; else item claude 0 "Claude Code" "was here before AV Gen"; fi
    fi
    tool_item ffmpeg "ffmpeg" formula ffmpeg
    tool_item gh "GitHub's command (signs out too)" formula gh
    tool_item cmake "CMake" formula cmake
    tool_item ninja "Ninja" formula ninja
    tool_item uv "uv" formula uv "$HOME/.local/bin/uv"
    if [ -x /opt/homebrew/bin/brew ] && ! not_ours homebrew; then
        if ours homebrew; then note="removes EVERYTHING installed with it"; else note="was here before AV Gen"; fi
        item homebrew 0 "Homebrew" "$note"
    fi
    [ "$SETUP" != only ] && [ -d /Library/Developer/CommandLineTools ] && item apple 0 "Apple's Command Line Tools" "other developer tools need them"
    [ -d "$PROJECTS" ] && item projects 0 "YOUR PROJECTS in Documents/AV Gen" "your own work"
}

chosen() { # is this id ticked?
    local i
    for ((i = 0; i < ${#IDS[@]}; i++)); do [ "${IDS[$i]}" = "$1" ] && [ "${TICKS[$i]}" = 1 ] && return 0; done
    return 1
}

show_items() {
    local i box
    for ((i = 0; i < ${#IDS[@]}; i++)); do
        if [ "${TICKS[$i]}" = 1 ]; then box="${OK}[x]$R"; else box="$D[ ]$R"; fi
        out "$(printf '  %2d %s %s%s' $((i + 1)) "$box" "${NAMES[$i]}" "${NOTES[$i]:+  $D(${NOTES[$i]})$R}")"
    done
}

choose_items() { # KEY "question" "what [x] and [ ] mean": ticks from the list
    local i n picks key=$1
    if [ "$MODE" = agent ]; then
        picks=$(saved "$key")
        if [ -z "$picks" ]; then
            say "$3"
            local ids=""
            for ((i = 0; i < ${#IDS[@]}; i++)); do
                n="[ ]"
                [ "${TICKS[$i]}" = 1 ] && n="[x]" && ids="$ids,${IDS[$i]}"
                out "  $n ${IDS[$i]}: ${NAMES[$i]}${NOTES[$i]:+ (${NOTES[$i]})}"
            done
            flush
            printf '@@ASK %s (text)\nquestion: %s\nsuggested: %s\nthen run: %s --set %s=id,id\n' "$key" "$2" "${ids:-,none}" "$AGAIN" "$key" | sed 's/^suggested: ,/suggested: /'
            exit 10
        fi
        for ((i = 0; i < ${#IDS[@]}; i++)); do
            case ",$picks," in *",${IDS[$i]},"*) TICKS[$i]=1 ;; *) TICKS[$i]=0 ;; esac
        done
        return
    fi
    while :; do
        show_items
        gap
        printf '  %s?%s Type numbers to tick or untick (for example 3 5), or Return to go on: ' "$C1" "$R"
        read_line
        [ -z "$REPLY" ] && return
        for n in $(printf '%s' "$REPLY" | tr -c '0-9' ' '); do
            i=$((10#$n - 1))
            [ $i -ge 0 ] && [ $i -lt ${#IDS[@]} ] && TICKS[$i]=$((1 - TICKS[i]))
        done
        gap
    done
}

brew_remove() { # id "Name" kind token [path when it was installed without Homebrew]
    chosen "$1" || return 0
    if [ $REHEARSE = 0 ] && [ -n "${5:-}" ] && ! brewed "--$3" "$4"; then drop "$2" "$5"; rm -f "$ST/installed/$1"; return 0; fi
    job "remove-$1" "Removed: $2" "HOMEBREW_NO_AUTO_UPDATE=1 /opt/homebrew/bin/brew uninstall --$3 $4" ||
        { LEFT=$((LEFT + 1)); dim "It was left. Another program may need it."; return 0; }
    [ $REHEARSE = 1 ] || rm -f "$ST/installed/$1"
}
drop() { # "Name" path...
    local name=$1 p
    shift
    for p in "$@"; do to_trash "$p" || { bad "$p could not be moved to the Trash."; LEFT=$((LEFT + 1)); return 0; }; done
    good "To the Trash: $name"
}

uninstall() {
    local i list="" f any=0
    LEFT=0
    gap
    say "${B}Uninstall AV Gen${R}"
    say "Folders go to the Trash, so you can still put them back. Nothing happens before your final yes."
    gap
    if [ $REHEARSE = 0 ] && pgrep -x avgen >/dev/null; then stop "AV Gen is running. Save, quit it, and run this again."; fi
    [ "$SETUP" = only ] || brew_env
    find_items
    [ ${#IDS[@]} -gt 0 ] || { good "Nothing of AV Gen's was found."; flush; return 0; }
    choose_items remove "Which of these should be removed?" "Found on this Mac. [x] = suggested, because AV Gen's installer added it."
    for ((i = 0; i < ${#IDS[@]}; i++)); do
        [ "${TICKS[$i]}" = 1 ] && any=1 && list="${list}• ${NAMES[$i]}"$'\n'
    done
    [ $any = 1 ] || { say "Nothing is ticked, so nothing was removed."; flush; return 0; }
    if [ "$MODE" = person ] || [ -z "$(saved remove_sure)" ]; then
        gap
        say "To be removed:"
        while IFS= read -r f; do [ -n "$f" ] && say "$f"; done <<EOF
$list
EOF
    fi
    yes_no remove_sure "Remove these now?" no accept || { say "Nothing was removed."; rm -f "$ST/answers/remove" "$ST/answers/remove_sure"; flush; return 0; }
    if chosen projects; then
        yes_no remove_projects "Your projects are your own work. Really move ALL of Documents/AV Gen to the Trash?" no accept ||
            { for ((i = 0; i < ${#IDS[@]}; i++)); do [ "${IDS[$i]}" = projects ] && TICKS[$i]=0; done; }
    fi
    gap

    # Read what a later step needs before the settings go.
    f=$(take_reader)
    chosen takes && [ -n "$f" ] && [ -f "$f/INSTALLED" ] && drop "Movement from video" "$f"
    chosen starters && drop "the avgen command and the Desktop icon" "$LAUNCHER" "$HOME/Desktop/AV Gen.command"
    if chosen settings; then
        drop "AV Gen's settings" "$HOME/Library/Application Support/avgen"
        dim "To end AV Gen's Claude sign-in everywhere as well: claude.ai > Settings > Claude Code."
    fi
    chosen caches && drop "caches" "$(getconf DARWIN_USER_CACHE_DIR)com.avgen.avgen" "$HOME/Library/Caches/avgen" "$HOME/Library/Caches/avgen-models"
    if chosen blender-mcp; then
        job remove-mcp "Removed: the Blender connector" "\"$(uv_bin)\" tool uninstall blender-mcp" && [ $REHEARSE = 0 ] && rm -f "$ST/installed/blender-mcp"
    fi
    if chosen claude; then
        drop "Claude Code" "$HOME/.local/bin/claude" "$HOME/.local/share/claude"
        [ $REHEARSE = 1 ] || rm -f "$ST/installed/claude"
    fi
    if chosen gemini; then
        drop "Antigravity CLI" "$HOME/.local/bin/agy"
        [ $REHEARSE = 1 ] || rm -f "$ST/installed/gemini"
    fi
    if chosen blackhole; then
        if [ "$MODE" = agent ] && [ ! -d "$BLACKHOLE" ]; then good "Removed: BlackHole"; else
            if brewed --cask blackhole-2ch; then by_hand remove_blackhole "Remove BlackHole (it asks for the Mac password)." "/opt/homebrew/bin/brew uninstall --cask blackhole-2ch"
            else by_hand remove_blackhole "Remove BlackHole (it asks for the Mac password)." "sudo mv \"$BLACKHOLE\" \"$HOME/.Trash/BlackHole2ch $(date +%s).driver\" && sudo pkgutil --forget audio.existential.BlackHole2ch"; fi
            if [ $REHEARSE = 0 ] && [ -d "$BLACKHOLE" ]; then warn "BlackHole is still here."; LEFT=$((LEFT + 1)); else
                good "Removed: BlackHole (gone after a restart)"
                rm -f "$ST/installed/blackhole"
                dim "If you made a Multi-Output Device, delete it in Audio MIDI Setup, and check the Mac's sound output."
            fi
        fi
    fi
    brew_remove blender Blender cask blender /Applications/Blender.app
    brew_remove github "GitHub Desktop" cask github
    brew_remove visual-studio-code "Visual Studio Code" cask visual-studio-code
    if chosen gh && [ $REHEARSE = 0 ]; then gh auth logout --hostname github.com >/dev/null 2>&1; fi
    brew_remove ffmpeg ffmpeg formula ffmpeg
    brew_remove gh "GitHub's command" formula gh
    brew_remove cmake CMake formula cmake
    brew_remove ninja Ninja formula ninja
    if chosen uv; then
        if [ $REHEARSE = 0 ] && [ -z "$(ls "$HOME/.local/share/uv/tools" 2>/dev/null)" ]; then drop "uv's downloads" "$HOME/.local/share/uv" "$HOME/.cache/uv"; fi
        [ $REHEARSE = 1 ] || brewed --formula uv || to_trash "$HOME/.local/bin/uvx"
        brew_remove uv uv formula uv "$HOME/.local/bin/uv"
    fi
    chosen app-ready && drop "AV Gen" "$APP" "$ST/previous/AV Gen.app" && { [ $REHEARSE = 1 ] || rm -f "$ST/held-back" "$ST/starting" "$ST/commit" "$ST/way" "$ST/setup" "$ST/going" "$ST/answers/setup" "$ST/assistant" "$ST/answers/assistant"; }
    chosen app && drop "AV Gen's code" "$DIR"
    chosen projects && drop "your projects" "$PROJECTS"
    if [ $REHEARSE = 0 ] && ! chosen homebrew && [ -f "$HOME/.zprofile" ] && /usr/bin/grep -q '# AV Gen installer$' "$HOME/.zprofile" && [ ! -e "$LAUNCHER" ]; then
        cp "$HOME/.zprofile" "$HOME/.zprofile.before-avgen-uninstall"
        # Homebrew's line stays while Homebrew does.
        /usr/bin/grep -v 'local/bin.*# AV Gen installer$' "$HOME/.zprofile.before-avgen-uninstall" > "$HOME/.zprofile"
        good "Our line in .zprofile is gone (a copy is beside it)"
    fi
    if chosen houdini; then
        manual remove_houdini "Open the Houdini Launcher, choose your Houdini version and Uninstall. Then move the Launcher to the Trash."
    fi
    if chosen homebrew; then
        by_hand remove_homebrew "Remove Homebrew and everything installed with it (it asks for the Mac password)." '/bin/bash -c "$(curl -fsSL https://raw.githubusercontent.com/Homebrew/install/HEAD/uninstall.sh)"'
        if [ $REHEARSE = 0 ] && [ ! -x /opt/homebrew/bin/brew ] && [ -f "$HOME/.zprofile" ]; then
            cp "$HOME/.zprofile" "$HOME/.zprofile.before-avgen-uninstall"
            /usr/bin/grep -v '# AV Gen installer$' "$HOME/.zprofile.before-avgen-uninstall" > "$HOME/.zprofile"
        fi
    fi
    if chosen apple; then
        by_hand remove_apple "Remove Apple's Command Line Tools (it asks for the Mac password)." "sudo mv /Library/Developer/CommandLineTools \"$HOME/.Trash/CommandLineTools-$(date +%s)\""
    fi

    gap
    if [ $LEFT = 0 ]; then
        good "Done."
        # Our own notes go last: they say what was here before.
        find_left
    else
        warn "$LEFT thing(s) stayed, as said above. Run this again to retry."
    fi
    say "Empty the Trash when you are sure, to get the space back."
    dim "macOS may still list AV Gen or Terminal under Privacy & Security > Microphone. You can switch it off there."
    rm -f "$ST/answers/remove" "$ST/answers/remove_sure" "$ST/answers/remove_projects" "$ST/answers/remove_houdini"
    rmdir "$ST/answers" "$ST" 2>/dev/null
    flush
}

find_left() { # when nothing we installed is left, our notes go too
    [ $REHEARSE = 1 ] && return 0
    [ -d "$DIR" ] || [ -d "$APP" ] && return 0
    [ -d "$BLACKHOLE" ] || rm -f "$ST/installed/blackhole"
    [ -z "$(ls "$ST/installed" 2>/dev/null)" ] && to_trash "$ST" && mkdir -p "$ST/answers"
    return 0
}

# ---- AV Gen is here: what to add --------------------------------------------------------------------------------------

here() { good "$1"; }
lacks() { # id "Name" "what is wrong with it, when it is there": something to tick
    if [ -n "${3:-}" ]; then warn "$2: needs attention, $3"; item "$1" 0 "$2" "$3"; else dim "·  $2: not here"; item "$1" 0 "$2" "${4:-}"; fi
}
find_missing() {
    local v c f
    if [ $REHEARSE = 1 ]; then here "AV Gen"
    else
        v=$("$BIN" --version 2>/dev/null | /usr/bin/grep -oE '[0-9]+\.[0-9]+\.[0-9]+' | head -1)
        c=$(plutil -extract revision raw -o - "$APP/Contents/Resources/VERSION.json" 2>/dev/null)
        [ $WAY = build ] && c=$(git -C "$DIR" rev-parse HEAD 2>/dev/null)
        here "AV Gen ${v:-}${c:+ (${c:0:9})}"
        if [ $WAY = build ]; then item update 0 "Look for a newer AV Gen and build it" ""
        elif ! newest; then dim "·  Whether there is a newer one could not be looked up."
        elif newer_out; then item update 0 "Update AV Gen" "to $N_VERSION, from $N_DATE, $((N_SIZE / 1000000)) MB"; fi
    fi
    MISSING=0
    v=$(claude_bin)
    if [ -z "$v" ]; then lacks claude "Claude, the assistant"
    elif claude_new_enough; then here "Claude Code"
    else lacks claude "Claude, the assistant" "too old for AV Gen"; fi
    if [ $OFFER_GEMINI = 1 ]; then
        v=$(agy_bin)
        if [ -z "$v" ]; then lacks gemini "Gemini, the assistant"
        elif agy_other; then lacks gemini "Gemini, the assistant" "the one here is not signed by Google"
        elif ! agy_new_enough; then lacks gemini "Gemini, the assistant" "too old for AV Gen"
        elif ! agy_signed_in; then lacks gemini "Gemini, the assistant" "not signed in"
        else here "Antigravity CLI, for Gemini"; fi
    fi
    if ! app Blender; then lacks blender "Blender and its connection" "" "free, about 1 GB"
    elif connector_ok 2>/dev/null; then here "Blender and its connection"
    else lacks blender "Blender and its connection" "Blender is here, its connection to AV Gen is not"; fi
    if [ $REHEARSE = 0 ] && [ -x "$HYTHON" ]; then here "Houdini"; else lacks houdini "Houdini Apprentice" "" "free, for non-commercial work"; fi
    if [ $REHEARSE = 0 ] && [ -d "$BLACKHOLE" ]; then
        if blackhole_waits; then here "BlackHole 2ch (restart the Mac to use it)"; else here "BlackHole 2ch"; fi
    else lacks blackhole "BlackHole 2ch, for sound from other apps" "" "free"; fi
    MISSING=${#IDS[@]}
    [ $MISSING = 1 ] && [ "${IDS[0]}" = update ] && MISSING=0
    if [ $REHEARSE = 0 ] && ls -d /Applications/Adobe\ Substance\ 3D* >/dev/null 2>&1; then here "Adobe Substance 3D"
    else item adobe 0 "About Adobe Substance 3D" "optional, paid; opens Adobe's page"; fi
    item again 0 "Go through everything again" ""
}
picked() { case ",$PICKED," in *",$1,"*) return 0 ;; esac; return 1; }

add_step() { # returns 1 when everything is to be gone through again
    local i
    step "What is on this Mac"
    IDS=() NAMES=() NOTES=() TICKS=()
    find_missing
    gap
    if [ $MISSING = 0 ]; then good "Nothing is missing."; gap; fi
    choose_items add "Which of these should be added?" "What can be added. Only what the person picks is touched; AV Gen itself stays unless they pick update."
    PICKED=$(saved add)
    if [ "$MODE" = person ]; then
        PICKED=""
        for ((i = 0; i < ${#IDS[@]}; i++)); do [ "${TICKS[$i]}" = 1 ] && PICKED="$PICKED,${IDS[$i]}"; done
    fi
    if picked again; then
        [ $REHEARSE = 1 ] || rm -rf "$ST/answers"
        return 1
    fi
    STEPS=0
    for i in claude gemini blender houdini blackhole adobe update; do picked $i && STEPS=$((STEPS + 1)); done
    if [ $STEPS = 0 ]; then say "Nothing was changed."; done_adding; return 0; fi
    picked blender && TICKED="$TICKED app_blender blender_mcp"
    picked houdini && TICKED="$TICKED app_houdini"
    picked blackhole && TICKED="$TICKED blackhole"
    picked adobe && TICKED="$TICKED adobe_page"
    picked update && TICKED="$TICKED update_now"
    TICKED="$TICKED ."
    if picked claude; then add_assistant claude gemini; claude_step; fi
    if picked gemini; then add_assistant gemini claude; gemini_step; fi
    picked blender && blender_step
    picked houdini && houdini_step
    if picked blackhole; then step "Sound from other apps"; blackhole_ask yes; fi
    picked adobe && adobe_step
    if picked update; then step "Update AV Gen"; if [ $REHEARSE = 1 ]; then pretend "download the newest AV Gen, check it, and put it in $APP"; else update; fi; fi

    STEPS=0
    step "Checking what was added"
    PROBLEMS=0
    if picked claude || picked gemini; then check_assistant; fi
    if picked blender || picked houdini; then check_apps; fi
    if picked blackhole; then probe 0 "BlackHole 2ch" "it is not there yet. Run avgen setup again" test -d "$BLACKHOLE"; fi
    if blackhole_waits; then warn "Restart your Mac before you use BlackHole for sound."; fi
    if picked claude && uses claude; then say "Sign in to Claude inside AV Gen: Settings > Claude > Accounts."; fi
    if picked blackhole; then gap; say "${B}Hearing other apps through BlackHole${R}"; blackhole_routing; fi
    done_adding
}
add_assistant() { # this one too, beside the other if that was picked before
    if uses "$2"; then ASSISTANT=both; else ASSISTANT=$1; fi
    keep_assistant
}
done_adding() {
    rm -f "$ST/answers/add"
    gap
    if [ "$MODE" = agent ]; then flush; echo "@@DONE Tell the person what was added and what still needs them, from the text above."; else good "Done."; gap; fi
}

change_assistant() { # avgen assistant
    [ $REHEARSE = 1 ] || [ -x "$BIN" ] || stop "AV Gen is not here yet. Run the installer first."
    [ "$MODE" = agent ] && [ $PICKED_ASSISTANT = 0 ] && [ $SET_ASSISTANT = 0 ] && [ ! -f "$ST/changing" ] && rm -f "$ST/answers/assistant"
    touch "$ST/changing"
    assistant_choice
    case "$ASSISTANT" in none) STEPS=0 ;; both) STEPS=2 ;; *) STEPS=1 ;; esac
    assistant_steps
    STEPS=0 PROBLEMS=0
    step "Checking the assistant"
    check_assistant
    uses claude && say "Sign in to Claude inside AV Gen: Settings > Claude > Accounts."
    uses claude || uses gemini || say "AV Gen works without an assistant. What was installed for one stays; avgen uninstall removes it."
    rm -f "$ST/changing"
    done_adding
}

# ---- from AV Gen Installer (the .pkg) ---------------------------------------------------------------------------------

# Its scripts run this as the logged-in person, never as root, once the app is in Applications. Nobody sees what it prints.
tell() { # a window with one button
    osascript -e 'on run a' -e 'display dialog (item 1 of a) with title "AV Gen" buttons {"OK"} default button 1' -e 'end run' "$1" >/dev/null 2>&1
}
in_terminal() { # words for install.sh, run in a Terminal window of the person's own
    local f="$ST/AV Gen setup.command"
    printf '#!/bin/bash\nclear\nexec bash "%s" %s\n' "$SELF" "$1" > "$f"
    chmod 700 "$f"
    open -a Terminal "$f" || tell "AV Gen is installed. The rest could not be started by itself: open Terminal, type avgen $2 and press Return."
}
# The one-time preparation (ADR-3454), so the first start is quick. macOS checks an app the first time it runs, and kills a
# background one whose starter (this installer's script) has gone meanwhile: so wait until it has said its first line,
# for 20 s at most. Whatever happens to it, the installation goes on; the first start then does the work.
prepare_first_start() {
    local log="$ST/prepare.log" i=0 pid
    [ $REHEARSE = 0 ] || return 0
    rm -f "$log"
    nohup "$BIN" --prepare > "$log" 2>&1 < /dev/null &
    pid=$!
    while [ $i -lt 200 ] && [ ! -s "$log" ] && kill -0 "$pid" 2>/dev/null; do sleep 0.1; i=$((i + 1)); done
    return 0
}
from_package() { # app | everything | add | claude | gemini | both | blackhole
    local said=""
    [ $AGREED = 1 ] && said=" agreed"
    [ "$(id -u)" != 0 ] || stop "Not as root."
    APP="${AVGEN_APP:-/Applications/AV Gen.app}" WAY=app
    paths
    [ -x "$BIN" ] || stop "AV Gen is not at $APP."
    case $1 in
        app) # an earlier choice of everything stays
            [ -n "$SETUP" ] || { SETUP=only; keep_setup; }
            echo app > "$ST/way"
            rm -f "$ST/going"
            make_command
            # Last, and only a help: macOS may guard Documents, and the installation does not depend on it.
            [ $REHEARSE = 1 ] || [ -d "$PROJECTS" ] || mkdir -p "$PROJECTS" 2>/dev/null || true
            prepare_first_start ;;
        everything)
            SETUP=everything
            keep_setup
            in_terminal "setup everything$said" setup ;;
        add) in_terminal "setup add" setup ;;
        claude | gemini | both) in_terminal "assistant $1" assistant ;;
        blackhole)
            [ -d "$BLACKHOLE" ] && return 0
            if get_blackhole && open "$ST/BlackHole2ch.pkg"; then record blackhole
            else tell "AV Gen is installed. BlackHole could not be downloaded and checked. When you are online, open Terminal, type avgen setup, press Return and tick BlackHole. Or get it from existential.audio/blackhole."; fi ;;
    esac
}

usage() { sed -n '2,16p' "$0" | sed 's/^# \{0,1\}//'; }

main() {
    local a k part=""
    CHOSEN=0 ADD=0 PICKED_ASSISTANT=0 SET_ASSISTANT=0 WANT_ASSISTANT=""
    AGAIN="bash \"$0\" --agent"
    for a in "$@"; do
        # A rehearsal keeps its answers apart from a real installation's.
        [ "$a" = --rehearse ] && REHEARSE=1 && ST="${TMPDIR:-/tmp}/avgen-rehearsal" && AGAIN="$AGAIN --rehearse"
    done
    # Started by Claude Code (or anything without a person at the keyboard): speak the agent's way.
    if [ ! -t 1 ] && [ -n "${CLAUDECODE:-}" ]; then MODE=agent; fi
    while [ $# -gt 0 ]; do
        a=$1
        shift
        case "$a" in
            install | check | update | previous | guide | uninstall) CMD=$a ;;
            setup) case "${1:-}" in only | everything) CHOSEN=1 SETUP=$1; save setup "$1"; shift ;; add) ADD=1; shift ;; esac ;;
            agreed) AGREED=1 ;;
            from-package)
                CMD=$a part=${1:-}
                case "$part" in app | everything | add | claude | gemini | both | blackhole) shift ;; *) stop "from-package: unknown part" ;; esac ;;
            assistant)
                CMD=$a
                case "${1:-}" in claude | none) PICKED_ASSISTANT=1 ;; gemini | both) [ $OFFER_GEMINI = 1 ] || stop "AV Gen cannot use Gemini yet."; PICKED_ASSISTANT=1 ;; esac
                [ $PICKED_ASSISTANT = 0 ] || { WANT_ASSISTANT=$1; shift; } ;;
            --agent) MODE=agent ;;
            --rehearse) REHEARSE=1 ;;
            --no-motion) MOTION=0 ;;
            --set)
                [ $# -gt 0 ] || stop "--set needs name=value"
                k=${1%%=*}
                case "$k" in *[!a-z_]* | "") stop "--set needs name=value" ;; esac
                [ "$k" = update_now ] && SET_UPDATE=${1#*=}
                [ "$k" = go_back ] && SET_BACK=${1#*=}
                save "$k" "${1#*=}"
                # An assistant picked again after an earlier no: its risks are asked again.
                case "$k" in assistant | add) for part in claude gemini; do [ "$(saved accept_$part)" != no ] || rm -f "$ST/answers/accept_$part"; done; part="" ;; esac
                case "$1" in setup=only | setup=everything) CHOSEN=1 SETUP=${1#*=} ;; assistant=*) SET_ASSISTANT=1 ;; esac
                shift ;;
            -h | --help) usage; exit 0 ;;
            *) echo "Unknown option: $a"; usage; exit 2 ;;
        esac
    done
    [ $CMD = install ] || AGAIN="$AGAIN $CMD"
    [ $ADD = 0 ] || AGAIN="$AGAIN setup add"
    colours
    if [ "$MODE" = person ]; then
        # The questions are read from the keyboard even when the script itself arrives through a pipe.
        if [ -t 0 ]; then exec 3<&0; elif { : < /dev/tty; } 2>/dev/null; then exec 3< /dev/tty; else exec 3< /dev/null; fi
        trap 'printf "\033[?25h\033[0m\n"; exit 130' INT TERM
    fi
    mkdir -p "$ST/log"
    if [ $CHOSEN = 1 ]; then find_assistant; else find_setup; fi
    [ $PICKED_ASSISTANT = 0 ] || ASSISTANT=$WANT_ASSISTANT
    case $CMD in
        from-package) from_package "$part"; exit 0 ;;
        check) find_way; [ "$SETUP" = only ] || brew_env; check_all; flush; [ $PROBLEMS = 0 ]; exit $? ;;
        update) update; exit 0 ;;
        previous) go_back; exit 0 ;;
        guide) find_way; first_run; guide; flush; exit 0 ;;
        uninstall) uninstall; exit 0 ;;
        assistant) find_way; logo; change_assistant; exit 0 ;;
    esac
    logo
    # AV Gen is here and no installation is half done: show what there is, and add only what is ticked.
    if [ $CHOSEN = 0 ]; then
        [ $REHEARSE = 1 ] || find_way
        if [ $ADD = 1 ] || { [ $REHEARSE = 0 ] && [ ! -f "$ST/going" ] && [ -x "$BIN" ]; }; then
            [ "$(id -u)" != 0 ] || stop "Please run this as yourself, without sudo."
            [ $WAY = build ] && brew_env
            if add_step; then exit 0; fi
        fi
    fi
    [ $REHEARSE = 1 ] || touch "$ST/going"
    machine
    choice_step
    terms
    if [ $SETUP = only ]; then
        assistant_steps
        only_extras
        download_step
        setup_step
        check_step
        finish
        exit 0
    fi
    way_step
    [ $WAY = build ] && { tools; github; }
    brew_env
    assistant_steps
    blender_step
    houdini_step
    extras
    if [ $WAY = build ]; then build_step; else download_step; fi
    setup_step
    check_step
    adobe_step
    finish
}

main "$@"
