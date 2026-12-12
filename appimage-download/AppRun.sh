#!/bin/sh
unset QT_PLUGIN_PATH QT_QPA_PLATFORM_PLUGIN_PATH

if [ -n "${APPIMAGE:-}" ] && [ -n "${HOST_HOME:-}" ] && [ "$HOME" != "$HOST_HOME" ]; then
    host_config=${HOST_XDG_CONFIG_HOME:-"$HOST_HOME/.config"}
    case ${XDG_CONFIG_HOME:-} in
        /*) portable_config=$XDG_CONFIG_HOME ;;
        *) portable_config=$HOME/.config ;;
    esac
    if [ "$host_config" != "$portable_config" ] && [ -f "$host_config/kdeglobals" ] &&
       [ ! -e "$portable_config/kdeglobals" ] && [ ! -L "$portable_config/kdeglobals" ]; then
        if ! mkdir -p "$portable_config" || ! cp -n "$host_config/kdeglobals" "$portable_config/kdeglobals"; then
            echo "Kaffeine: could not initialize portable KDE theme settings" >&2
        fi
    fi
fi

export VLC_PLUGIN_PATH="$SHARUN_DIR/lib/vlc/plugins"
export PATH_MAPPING="/usr/share/kaffeine:$SHARUN_DIR/share/kaffeine,/usr/lib/x86_64-linux-gnu/libexec/kf6/kioworker:$SHARUN_DIR/bin/kioworker,/usr/lib/x86_64-linux-gnu/libexec/kf6/kioexec:$SHARUN_DIR/bin/kioexec,/usr/lib/x86_64-linux-gnu/libexec/kf6/kiod6:$SHARUN_DIR/bin/kiod6"
export PATHMAP_REVERSE=0
exec "$SHARUN_DIR/bin/kaffeine" "$@"
