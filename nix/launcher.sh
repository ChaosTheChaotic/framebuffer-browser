#!/usr/bin/env bash
set -euo pipefail
export FBBROWSER_POINTER_SPEED="${FBBROWSER_POINTER_SPEED:-@pointerSpeedDefault@}"
export PATH="@path@${PATH:+:$PATH}"

real_bin='@unwrapped@'
vt_reset='@vtReset@'
cursix_shim='@cursixShim@'
unpack_crx='@unpackCrx@'
backend="${FBBROWSER_BACKEND:-@defaultBackend@}"
dry_run=0
debug=0
action=run
action_arg=""

die() {
	printf 'fbbrowser: error: %s\n' "$*" >&2
	exit 1
}
warn() { printf 'fbbrowser: warning: %s\n' "$*" >&2; }
note() { printf 'fbbrowser: %s\n' "$*" >&2; }

usage() {
	cat <<EOF
Usage: fbbrowser [options] [URL]

Options:
  -b, --backend <auto|eglfs|fb|wayland>
                  Qt platform backend (default: $backend)
        auto     eglfs if a KMS-capable DRM node exists, else linuxfb
        eglfs    accelerated, needs a DRM node with display outputs
        fb       linuxfb. Qt6 WebEngine needs OpenGL, which linuxfb lacks,
                 so expect it NOT to render web content
        wayland  run as a normal window (for testing inside a compositor)
  -d, --debug     Enable Qt platform logging
  -n, --dry-run   Print the chosen backend and environment, don't start
  -h, --help      Show this help

Extensions (Manifest V3 only; these commands do not start the browser):
  --install-extension <src>
                  <src> is a Chrome Web Store URL, a bare 32 letter extension
                  id, a URL or file of a .crx/.zip, or an unpacked directory.
                  It is unpacked into the extension folder and loaded on every
                  start. Restart the browser afterwards.
  --list-extensions
                  List installed extensions (name and version)
  --chromium-version
                  Print the Chromium version of the bundled Qt WebEngine
  --display-scale
                  Print the UI scale factor that auto-detection picks for the
                  connected display, and the numbers it is based on
  --remove-extension <name>
                  Remove one, using the name that --list-extensions prints

Only one URL is accepted (the browser reads just argv[1]). Chromium flags
cannot be passed as arguments; use QTWEBENGINE_CHROMIUM_FLAGS instead.

Keys: Ctrl+Q quit, Ctrl+Left / Ctrl+Right back / forward, Ctrl+T new tab,
Ctrl+W close tab, Ctrl+L focus the address bar, Ctrl+R reload, Esc leave
fullscreen. Closing the last tab quits.

Address bar: a leading ? forces a web search; ./x ../x ~/x and existing /x
paths open files; host:port, IP addresses, localhost and known TLDs are URLs
(https, or http for ports, IPs and .local/.lan/.test/.internal names);
anything else is searched.

General (keys in config.json):
  url              "https://..."  start-up URL; a URL given on the command
                                  line wins over this
  width, height    0              window size in scaled units (pixels divided
                                  by the UI scale); 0 = full screen
  scale            "auto"         UI scale factor for eglfs/linuxfb. "auto"
                                  (or 0) derives it from the display's
                                  resolution and physical size; a number such
                                  as 2 or 1.5 forces it. See --display-scale
  proxyHost        ""             HTTP proxy hostname; empty = no proxy
  proxyPort        0              HTTP proxy port
  searchUrl        "https://duckduckgo.com/?q=%s"
                                  search URL template; %s is replaced by the
                                  percent-encoded query. Must be http(s) and
                                  contain %s
  tldUpdate        true/false     refresh the public-suffix (IANA TLD) list in
                                  the background; it decides whether a typed
                                  word is treated as a hostname or a search
  extensionDirs    ["/path"]      extra folders holding unpacked Chrome
                                  extensions; each entry may itself be an
                                  extension (has manifest.json) or contain
                                  subfolders that do. Relative paths are
                                  relative to the config directory. Extensions
                                  from --install-extension are always loaded

Ad blocking (keys in config.json):
  adblock          true/false   master switch (default true)
  adblockDownload  true/false   download + auto-refresh filter lists; false uses
                                only already-cached lists and adblockDirs
  adblockDirs      ["/path"]    folders whose *.txt files (ABP/uBO syntax, not
                                hosts files) are added to the rules; read at
                                start-up and after each list refresh
  adblockLists     ["https://"] replace the built-in uBO/EasyList set
  adblockTtlHours  96           refresh period for lists without "! Expires:"
  adblockResources "https://"   scriptlet resources.json (default: Brave's);
                                "" turns scriptlets off
  adblockScriptletHosts ["host"]
                                only these hosts get scriptlet and cosmetic
                                filtering (default: the YouTube hosts, which
                                also enables the built-in YouTube handling;
                                [] turns all of that off). Other sites only
                                get network blocking.
  Lists are cached in \${XDG_CACHE_HOME:-~/.cache}/framebuffer-browser/adblock

File chooser (keys in config.json):
  fileChooser      "builtin"    what a page's file picker (<input type=file>)
                                opens. "builtin" is Qt's own dialog; "terminal"
                                swaps the window for a shell in an embedded
                                terminal. The shell runs as you in your
                                environment, so there is no login: run
                                yield <path> to pick, exit (or Ctrl+D) to cancel
  chooserShell     ""           program for the terminal, must accept -i;
                                empty = your shell (SHELL)
  chooserFont      ""           terminal font family; empty = system monospace
  chooserFontSize  13           terminal font size in points

Vim keys (keys in config.json):
  vimKeys          true/false   vimium-style keys on web pages (default true)
  vimKeysDisabledHosts ["host"]
                                pages where the vim keys stay off; a host also
                                covers its subdomains. They also stand down by
                                themselves in fullscreen, under pointer lock and
                                while a canvas has focus. Alt+V switches them
                                off / on for the current page (for games)

Environment:
  FBBROWSER_BACKEND          Default for --backend
  FBBROWSER_CONFIG_DIR       Directory holding config.json
                             (default: \${XDG_CONFIG_HOME:-~/.config}/fbbrowser)
  FBBROWSER_DRM_DEVICE       DRM node for eglfs, e.g. /dev/dri/card2
                             (default: first node that has display outputs)
  FBBROWSER_FB_DEVICE        Framebuffer node for linuxfb (default: first usable /dev/fb*)
  FBBROWSER_KEYBOARD_DEV     Pin keyboard to an evdev node (eventN or full path)
  FBBROWSER_MOUSE_DEV        Pin mouse to an evdev node
  FBBROWSER_TOUCHSCREEN_DEV  Pin touchscreen to an evdev node
                             Setting any *_DEV switches Qt from libinput
                             (auto-discovery, the default) to plain evdev.
  FBBROWSER_HWCURSOR         Set to 1 to use the hardware cursor under eglfs. Off by
                             default: some drivers (e.g. Asahi) reject Qt's cursor
                             ioctls, spamming "Failed to move cursor on screen"
  FBBROWSER_CHOOSER_DIR      Folder with the file chooser's session and yield
                             scripts (default: chooser/ next to the browser
                             binary, where the Nix package installs them)
  FBBROWSER_EXTENSIONS_DIR   Where --install-extension puts extensions and the
                             browser looks for them (default:
                             \${XDG_DATA_HOME:-~/.local/share}/framebuffer-browser/extensions)
  FBBROWSER_CHROME_VERSION   Chrome version claimed when downloading from the
                             Web Store. Default: the Chromium base version of
                             the Qt WebEngine this browser runs on (see
                             fbbrowser --chromium-version)
  QT_QPA_EGLFS_KMS_CONFIG    Your own Qt KMS JSON; stops the launcher generating one
                             (then hwcursor is whatever your JSON says)
  QT_QPA_PLATFORM            If set and backend is 'auto', used as-is (no detection)
  FBBROWSER_SCALE            UI scale factor, "auto" or a number; wins over
                             "scale" in config.json. QT_SCALE_FACTOR, if set,
                             wins over both
	FBBROWSER_POINTER_SPEED    Touchpad speed, -1.0 .. 1.0 (0 = unchanged).
	                           Applied by cursix; real mice are untouched
	                           (use RAW_CURSIX_MOUSE_SPEED for those). Applies
	                           to eglfs/linuxfb only. All RAW_CURSIX_* variables
	                           are honoured; FBBROWSER_SCROLL_* still work as
	                           aliases. Under Qt's libinput mode the touchpad
	                           reshaping stands down (libinput already does it);
	                           set any FBBROWSER_*_DEV to use plain evdev.

  FBBROWSER_SCROLL_MODE      auto (default) | synth | off
                             auto   – filter 1-finger trackpad scroll and keep
                                      driver-provided 2-finger scroll; synthesise
                                      if the driver never emits any wheel event
                             synth  – always synthesise from 2-finger motion
                             off    – do not touch scroll events at all
  FBBROWSER_SCROLL_THRESHOLD Pixels of two-finger motion per wheel notch when
                             synthesising (default 20)
  FBBROWSER_SCROLL_NATURAL   1 (default, Mac-style) or 0 (traditional wheel
                             direction) for the synthesised scroll
  FBBROWSER_SCROLL_DEBUG     Non-empty: log every scroll decision to stderr
  FBBROWSER_SCROLL_STRIP     0 = stop filtering events to match the capabilities
                             the shim reports (troubleshooting)
  FBBROWSER_SCROLL_CLAIM     0 = turn off the per-device-name de-duplication
                             (troubleshooting)
  FBBROWSER_SCROLL_PRIMARY_FD  Only apply the shim to this file descriptor
                             (troubleshooting, see the debug output)

If a crash leaves a text VT dead (blank, no keyboard), run from another VT
or over SSH:  sudo fbbrowser-vt-reset /dev/ttyN
EOF
}

while [ $# -gt 0 ]; do
	case "$1" in
		-b | --backend)
			[ $# -ge 2 ] || die "$1 needs a value (auto, eglfs, fb or wayland)"
			backend=$2
			shift 2
			;;
		--backend=*)
			backend=${1#*=}
			shift
			;;
		-d | --debug)
			debug=1
			shift
			;;
		-n | --dry-run)
			dry_run=1
			shift
			;;
		--install-extension | --remove-extension)
			[ $# -ge 2 ] || die "$1 needs a value (see --help)"
			action=${1#--}
			action=${action%-extension}
			action_arg=$2
			shift 2
			;;
		--install-extension=* | --remove-extension=*)
			action=${1#--}
			action=${action%%-extension=*}
			action_arg=${1#*=}
			shift
			;;
		--list-extensions)
			action=list
			shift
			;;
		--chromium-version)
			action=chromium
			shift
			;;
		--display-scale)
			action=scale
			shift
			;;
		-h | --help)
			usage
			exit 0
			;;
		--)
			shift
			break
			;;
		-*) die "unknown option '$1' (the browser would treat it as a URL; see --help)" ;;
		*) break ;;
	esac
done

# Extensions live in a writable folder the browser also scans, so they work
# even when config.json is read only (NixOS module).
ext_dir() {
	printf '%s\n' "${FBBROWSER_EXTENSIONS_DIR:-${XDG_DATA_HOME:-${HOME:?HOME is not set}/.local/share}/framebuffer-browser/extensions}"
}

# Chromium base version of the Qt WebEngine this build runs on, asked of the
# binary itself. The Web Store uses it to pick an extension release that works.
chromium_version() {
	local v=${FBBROWSER_CHROME_VERSION:-}
	[ -n "$v" ] || v=$("$real_bin" --chromium-version 2>/dev/null || true)
	case "$v" in
		[0-9]*.[0-9]*.[0-9]*.[0-9]*) printf '%s\n' "$v" ;;
		*) printf '134.0.0.0\n' ;; # oldest base of any Qt with extension support
	esac
}

install_extension() {
	local src=$1 dir name file="" id="" tmp
	local store_re='^https://(chromewebstore\.google\.com|chrome\.google\.com/webstore)/.*/([a-p]{32})([/?#]|$)'
	local dl=(curl -fsSL --retry 2 --connect-timeout 15)

	dir=$(ext_dir)
	mkdir -p "$dir"
	tmp=$(mktemp -d "$dir/.tmp.XXXXXX")
	trap "rm -rf ${tmp@Q}" EXIT # expanded now: $tmp is local and gone when the trap runs

	if [[ $src =~ ^[a-p]{32}$ ]]; then
		id=$src
	elif [[ $src =~ $store_re ]]; then
		id=${BASH_REMATCH[2]}
	fi

	if [ -n "$id" ]; then
		name=$id
		file=$tmp/ext.crx
		note "downloading $id from the Chrome Web Store"
		"${dl[@]}" -o "$file" \
			"https://clients2.google.com/service/update2/crx?response=redirect&prodversion=$(chromium_version)&acceptformat=crx2,crx3&x=id%3D${id}%26installsource%3Dondemand%26uc" ||
			die "download failed (wrong id, or the store refused the request)"
	elif [[ $src == http://* || $src == https://* ]]; then
		name=$(basename "${src%%[?#]*}")
		name=${name%.*}
		file=$tmp/ext.crx
		"${dl[@]}" -o "$file" "$src" || die "download failed: $src"
	elif [ -f "$src" ]; then
		file=$src
		name=$(basename "$src")
		name=${name%.*}
	elif [ -d "$src" ]; then
		name=$(basename "$(cd "$src" && pwd)")
	else
		die "'$src' is not an extension id, Web Store URL, URL, file or directory"
	fi
	name=${name//[^A-Za-z0-9._-]/_}
	case "$name" in '' | .*) name=extension ;; esac

	if [ -n "$file" ]; then
		"$unpack_crx" "$file" "$tmp/x" || die "could not unpack $src"
	else
		[ -f "$src/manifest.json" ] || die "$src has no manifest.json"
		cp -R --no-preserve=mode,ownership "$src" "$tmp/x"
	fi
	chmod -R u+rwX "$tmp/x"
	rm -rf "$tmp/x/_metadata" # reserved name, makes Chromium refuse unpacked extensions
	grep -Eq '"manifest_version"[[:space:]]*:[[:space:]]*3' "$tmp/x/manifest.json" ||
		die "$src is not a Manifest V3 extension; Qt WebEngine only loads Manifest V3"

	rm -rf "${dir:?}/$name"
	mv "$tmp/x" "$dir/$name"
	note "installed '$name' in $dir (restart the browser to load it)"
}

list_extensions() {
	local dir d n
	dir=$(ext_dir)
	for d in "$dir"/*/; do
		[ -f "${d}manifest.json" ] || continue
		n=${d%/}
		printf '%s\t%s\n' "${n##*/}" \
			"$(sed -n 's/.*"version"[[:space:]]*:[[:space:]]*"\([^"]*\)".*/\1/p' "${d}manifest.json" | head -n1)"
	done
}

remove_extension() {
	local dir name=$1
	dir=$(ext_dir)
	case "$name" in '' | */* | .*) die "invalid extension name '$name'" ;; esac
	[ -d "$dir/$name" ] || die "no installed extension '$name' (see --list-extensions)"
	rm -rf "${dir:?}/$name"
	note "removed '$name'"
}

if [ "$action" != run ]; then
	[ $# -eq 0 ] || die "unexpected argument '$1'"
	case "$action" in
		install) install_extension "$action_arg" ;;
		remove) remove_extension "$action_arg" ;;
		list) list_extensions ;;
		chromium) "$real_bin" --chromium-version ;;
		scale) "$real_bin" --display-scale ;;
	esac
	exit 0
fi

[ $# -le 1 ] || die "at most one URL is accepted"
url=${1:-}

case "$backend" in
	auto | eglfs | fb | wayland) ;;
	linuxfb) backend=fb ;;
	*) die "invalid backend '$backend' (expected auto, eglfs, fb or wayland)" ;;
esac

# Character device among the arguments that we can read and write
usable_node() {
	local n
	for n in "$@"; do
		if [ -c "$n" ] && [ -r "$n" ] && [ -w "$n" ]; then
			printf '%s\n' "$n"
			return 0
		fi
	done
	return 1
}

any_node() {
	local n
	for n in "$@"; do
		if [ -c "$n" ]; then return 0; fi
	done
	return 1
}

# Only KMS (display) devices have connector entries in sysfs
has_connectors() {
	local c s
	for c in /sys/class/drm/"$1"-*; do
		[ -e "$c" ] || continue
		if [ "${2:-}" = connected ]; then
			s=""
			{ read -r s <"$c/status"; } 2>/dev/null || true
			[ "$s" = connected ] || continue
		fi
		return 0
	done
	return 1
}

# First usable KMS node, preferring one with a connected display.
find_kms_node() {
	local pass n
	for pass in connected any; do
		for n in /dev/dri/card*; do
			if [ -c "$n" ] && has_connectors "${n##*/}" "$pass" && usable_node "$n" >/dev/null; then
				printf '%s\n' "$n"
				return 0
			fi
		done
	done
	return 1
}

explain_no_kms() {
	local n have_kms=0
	for n in /dev/dri/card*; do
		if [ -c "$n" ] && has_connectors "${n##*/}" any; then have_kms=1; fi
	done
	if [ "$have_kms" = 1 ]; then
		warn "a KMS-capable DRM device exists but $(id -un) cannot read/write it (groups: $(id -nG))."
		warn "  Add the user to the 'video' group, or log in on the local seat."
	elif any_node /dev/dri/card*; then
		warn "DRM nodes exist but none has display outputs (render-only GPU?)."
		warn "  If you know the right one, set FBBROWSER_DRM_DEVICE=/dev/dri/cardN."
	else
		warn "no DRM device found."
	fi
}

explain_no_fb() {
	if any_node /dev/fb*; then
		warn "framebuffer device exists but $(id -un) cannot read/write it (groups: $(id -nG))."
		warn "  Add the user to the 'video' group."
	else
		warn "no framebuffer device found."
	fi
}

evdev_path() { case "$1" in /*) printf '%s' "$1" ;; *) printf '/dev/input/%s' "$1" ;; esac }

drm_node=${FBBROWSER_DRM_DEVICE:-}
if [ -z "$drm_node" ]; then drm_node=$(find_kms_node || true); fi
if [ -n "${FBBROWSER_FB_DEVICE:-}" ]; then
	fb_node=$FBBROWSER_FB_DEVICE
else
	fb_node=$(usable_node /dev/fb* || true)
fi

resolved=$backend
if [ "$backend" = auto ]; then
	if [ -n "${QT_QPA_PLATFORM:-}" ]; then
		resolved=env
		note "backend: using QT_QPA_PLATFORM=$QT_QPA_PLATFORM from the environment"
	elif [ -n "$drm_node" ]; then
		resolved=eglfs
	elif [ -n "$fb_node" ]; then
		resolved=fb
		note "backend: no usable KMS node, falling back to linuxfb ($fb_node)"
		explain_no_kms
	else
		explain_no_kms
		explain_no_fb
		die "no usable display device for either eglfs or linuxfb"
	fi
elif [ "$backend" = eglfs ] && [ -z "$drm_node" ]; then
	# Starting anyway causes a crash that ends up rendering the TTY unusable
	explain_no_kms
	die "no usable KMS node for eglfs (set FBBROWSER_DRM_DEVICE to override detection)"
elif [ "$backend" = fb ] && [ -z "$fb_node" ]; then
	explain_no_fb
	warn "continuing anyway because --backend fb was forced"
fi

# eglfs/fb take over a kernel VT; wayland and externally chosen platforms do not.
vt_owner=0
if [ "$resolved" = eglfs ] || [ "$resolved" = fb ]; then vt_owner=1; fi

if [ "$vt_owner" = 1 ]; then
	if [ -n "${WAYLAND_DISPLAY:-}${DISPLAY:-}" ]; then
		warn "a graphical session is running (WAYLAND_DISPLAY/DISPLAY set); $resolved cannot take the"
		warn "  display from it. Switch to a text VT, or use --backend wayland to test."
	fi
	if [ -t 0 ]; then
		tty_name=$(tty || true)
		case "$tty_name" in
			/dev/tty[0-9]*) ;;
			*)
				warn "stdin is '$tty_name', not a kernel VT. Inside a terminal emulator (bcon, kmscon, ssh, ...)"
				warn "  the display is usually owned by someone else. Use a plain getty VT."
				;;
		esac
	fi
	if ! usable_node /dev/input/event* >/dev/null; then
		warn "no readable /dev/input/event* nodes: keyboard and mouse will not work."
		warn "  Add the user to the 'input' group."
	fi
fi

if [ -z "${XDG_RUNTIME_DIR:-}" ]; then
	warn "XDG_RUNTIME_DIR is not set (no logind session?): PipeWire/Bluetooth audio will not work."
fi

evdev=0
if [ -n "${FBBROWSER_KEYBOARD_DEV:-}" ]; then
	export QT_QPA_EVDEV_KEYBOARD_PARAMETERS="$(evdev_path "$FBBROWSER_KEYBOARD_DEV"):grab=1"
	evdev=1
else
	export QT_QPA_EVDEV_KEYBOARD_PARAMETERS="grab=1"
fi
if [ -n "${FBBROWSER_MOUSE_DEV:-}" ]; then
	export QT_QPA_EVDEV_MOUSE_PARAMETERS="$(evdev_path "$FBBROWSER_MOUSE_DEV")"
	evdev=1
fi
if [ -n "${FBBROWSER_TOUCHSCREEN_DEV:-}" ]; then
	export QT_QPA_EVDEV_TOUCHSCREEN_PARAMETERS="$(evdev_path "$FBBROWSER_TOUCHSCREEN_DEV")"
	evdev=1
fi

export QT_QPA_ENABLE_TERMINAL_KEYBOARD=0

if [ "$debug" = 1 ]; then
	export QT_LOGGING_RULES="${QT_LOGGING_RULES:+$QT_LOGGING_RULES;}qt.qpa.*=true"
	export QT_QPA_EGLFS_DEBUG=1
fi

# config.json lives in the working directory, so give it a stable one.
config_dir="${FBBROWSER_CONFIG_DIR:-${XDG_CONFIG_HOME:-${HOME:?HOME is not set}/.config}/fbbrowser}"

FBBROWSER_EXTENSIONS_DIR=$(ext_dir)
export FBBROWSER_EXTENSIONS_DIR

hwcursor=false
if [ "${FBBROWSER_HWCURSOR:-0}" = 1 ]; then hwcursor=true; fi

write_kms_json=0
case "$resolved" in
	eglfs)
		export QT_QPA_PLATFORM=eglfs
		export QT_QPA_EGLFS_INTEGRATION=eglfs_kms
		if [ "$evdev" = 1 ]; then export QT_QPA_EGLFS_NO_LIBINPUT=1; fi
		# Qt has no env var for the DRM node; it only reads "device" from this JSON.
		# "hwcursor": false makes Qt draw a software cursor instead.
		if [ -z "${QT_QPA_EGLFS_KMS_CONFIG:-}" ]; then
			# config_dir may be read only (due to NixOS module), so prefer the runtime dir
			export QT_QPA_EGLFS_KMS_CONFIG="${XDG_RUNTIME_DIR:-$config_dir}/fbbrowser-kms.json"
			write_kms_json=1
		fi
		;;
	fb)
		warn "linuxfb has no OpenGL and Qt6 WebEngine needs it: web content will most likely not render."
		export QT_QPA_PLATFORM="linuxfb:fb=${fb_node:-/dev/fb0}:nographicsmodeswitch=1"
		export QT_QPA_FB_FORCE_FULLSCREEN=1
		if [ "$evdev" = 1 ]; then export QT_QPA_FB_NO_LIBINPUT=1; fi
		case " ${QTWEBENGINE_CHROMIUM_FLAGS:-} " in
			*" --disable-gpu "*) ;;
			*) export QTWEBENGINE_CHROMIUM_FLAGS="--disable-gpu${QTWEBENGINE_CHROMIUM_FLAGS:+ $QTWEBENGINE_CHROMIUM_FLAGS}" ;;
		esac
		;;
	wayland)
		export QT_QPA_PLATFORM=wayland
		;;
esac

# Resolve ./relative URLs before we change directory.
case "$url" in ./*) url="file://$PWD/${url#./}" ;; esac

preload=""
if [ "$vt_owner" = 1 ]; then
	# One library: VT switching, touchpad MT->REL + 2-finger scroll, and
	# per-device-class pointer speed, in a fixed internal order.
	# Legacy FBBROWSER_* / QT_QPA_EGLFS_DEBUG vars are honoured as aliases.
	preload=$cursix_shim
	if [ "${FBBROWSER_VT_SWITCH:-1}" = 0 ]; then
		export RAW_CURSIX_VT="${RAW_CURSIX_VT:-0}"
	fi
fi

cmd=("$real_bin")
if [ -n "$preload" ]; then
	cmd=(env "LD_PRELOAD=$preload${LD_PRELOAD:+:$LD_PRELOAD}" "$real_bin")
fi
if [ -n "$url" ]; then cmd+=("$url"); fi

if [ "$dry_run" = 1 ]; then
	printf 'backend:    %s\n' "$resolved"
	printf 'drm node:   %s\n' "${drm_node:-<none>}"
	printf 'config dir: %s\n' "$config_dir"
	printf 'extensions: %s\n' "$FBBROWSER_EXTENSIONS_DIR"
	while IFS= read -r name; do
		case "$name" in QT_QPA_* | QTWEBENGINE_* | QT_LOGGING_* | QT_SCALE_* | FBBROWSER_SCALE) printf '%s=%s\n' "$name" "${!name}" ;; esac
	done < <(env | sed 's/=.*$//' | sort)
	if [ "$write_kms_json" = 1 ]; then printf 'kms.json:   {"device": "%s", "hwcursor": %s}\n' "$drm_node" "$hwcursor"; fi
	printf 'command:   '
	printf ' %q' "${cmd[@]}"
	printf '\n'
	exit 0
fi

mkdir -p "$config_dir"
if [ ! -e "$config_dir/config.json" ]; then
	cat >"$config_dir/config.json" <<'JSON'
{
  "url": "https://google.com",
  "width": 0,
  "height": 0,
  "proxyHost": "",
  "proxyPort": 0,
  "adblock": true,
  "adblockDownload": true,
  "adblockDirs": []
}
JSON
fi
if [ "$write_kms_json" = 1 ]; then
	printf '{\n  "device": "%s",\n  "hwcursor": %s\n}\n' "$drm_node" "$hwcursor" >"$QT_QPA_EGLFS_KMS_CONFIG"
fi
cd "$config_dir"

if [ "$vt_owner" = 0 ]; then
	exec "${cmd[@]}"
fi

# Clean up if crash
restore_vt() {
	if [ "$resolved" = fb ]; then
		if [ -t 1 ]; then setterm -cursor on || true; fi
		cat /dev/zero >"${fb_node:-/dev/fb0}" 2>/dev/null || true
	fi
	if [ -t 0 ]; then "$vt_reset" 2>/dev/null || true; fi
}
trap restore_vt EXIT
if [ "$resolved" = fb ] && [ -t 1 ]; then setterm -cursor off || true; fi
rc=0
"${cmd[@]}" || rc=$?
exit "$rc"
