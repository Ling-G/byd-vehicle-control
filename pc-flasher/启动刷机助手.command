#!/bin/zsh
set -eu
cd "${0:A:h}"
export PATH="$PATH:/opt/homebrew/bin:/usr/local/bin"

if [[ ! -x .venv/bin/python ]]; then
    python_cmd="${commands[python3.13]:-${commands[python3]:-}}"
    if [[ -z "$python_cmd" ]] || ! "$python_cmd" -c 'import sys; sys.exit(sys.version_info < (3, 10))'; then
        echo "需要 Python 3.10 或更新版本，建议安装 Python 3.13。详见 pc-flasher/macos.md。" >&2
        exit 1
    fi
    "$python_cmd" -m venv .venv
fi

if ! cmp -s requirements.txt .venv/requirements-installed.txt; then
    .venv/bin/python -m pip install --disable-pip-version-check -r requirements.txt >&2
    cp requirements.txt .venv/requirements-installed.txt
fi

.venv/bin/python prepare_firmware.py
exec .venv/bin/python flasher_app.py "$@"
