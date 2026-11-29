#!/bin/sh
# Game IQ query CLI for Linux, macOS and Git Bash: finds a Python 3 and runs gameiq_query.py with the
# same arguments. From the project root:
#     sh Plugins/UnrealGameIQ/scripts/gameiq_query.sh search "player input" --kind blueprint
# Interpreter order: $GAMEIQ_PYTHON, python3, python, py -3, then the Unreal Engine's bundled Python
# (an engine above the plugin folder, else the engine named by the project's EngineAssociation).

here=$(cd "$(dirname "$0")" && pwd)
script="$here/gameiq_query.py"

usable() { "$@" -c 'import sys; sys.exit(0 if sys.version_info >= (3, 8) else 1)' >/dev/null 2>&1; }

if [ -n "$GAMEIQ_PYTHON" ] && usable "$GAMEIQ_PYTHON"; then exec "$GAMEIQ_PYTHON" "$script" "$@"; fi
for py in python3 python; do
    if usable "$py"; then exec "$py" "$script" "$@"; fi
done
if usable py -3; then exec py -3 "$script" "$@"; fi

engine_python=""
case "$(uname -s)" in
    MINGW* | MSYS* | CYGWIN*)
        # Windows shell: the PowerShell helper knows the launcher and source-build registries.
        ps1="$here/find-engine-python.ps1"
        if command -v cygpath >/dev/null 2>&1; then ps1=$(cygpath -w "$ps1"); fi
        engine_python=$(powershell.exe -NoProfile -ExecutionPolicy Bypass -File "$ps1" 2>/dev/null | tr -d '\r')
        ;;
    *)
        case "$(uname -s)" in Darwin) platform=Mac ;; *) platform=Linux ;; esac
        relative="Engine/Binaries/ThirdParty/Python3/$platform/bin/python3"
        plugin_dir=$(dirname "$here")
        dir=$plugin_dir
        while [ -n "$dir" ] && [ "$dir" != "/" ]; do
            if [ -x "$dir/$relative" ]; then engine_python="$dir/$relative"; break; fi
            dir=$(dirname "$dir")
        done
        if [ -z "$engine_python" ]; then
            # The .uproject above the plugin: EngineAssociation is a version ("5.9") or a source-build id.
            dir=$plugin_dir
            while [ -n "$dir" ] && [ "$dir" != "/" ]; do
                uproject=$(ls "$dir"/*.uproject 2>/dev/null | head -n 1)
                if [ -n "$uproject" ]; then
                    assoc=$(sed -n 's/.*"EngineAssociation"[[:space:]]*:[[:space:]]*"\([^"]*\)".*/\1/p' "$uproject" | head -n 1)
                    for root in \
                        "$(sed -n "s/^$assoc=//p" "$HOME/.config/Epic/UnrealEngine/Install.ini" 2>/dev/null | head -n 1)" \
                        "/Users/Shared/Epic Games/UE_$assoc" "$HOME/UnrealEngine/UE_$assoc"; do
                        if [ -n "$assoc" ] && [ -n "$root" ] && [ -x "$root/$relative" ]; then
                            engine_python="$root/$relative"; break
                        fi
                    done
                    break
                fi
                dir=$(dirname "$dir")
            done
        fi
        ;;
esac
if [ -n "$engine_python" ] && usable "$engine_python"; then exec "$engine_python" "$script" "$@"; fi

echo "gameiq_query: no Python 3.8+ found (tried GAMEIQ_PYTHON, python3, python, py -3 and the engine's bundled Python)." >&2
echo "Set GAMEIQ_PYTHON to an interpreter, e.g. <engine>/Engine/Binaries/ThirdParty/Python3/<platform>/bin/python3" >&2
exit 127
