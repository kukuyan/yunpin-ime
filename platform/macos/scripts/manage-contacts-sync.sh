#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-only
set -euo pipefail

label=io.github.kukuyan.yunpin.contacts
domain="gui/$(id -u)"
service="$domain/$label"
agents="$HOME/Library/LaunchAgents"
plist="$agents/$label.plist"
logs="$HOME/Library/Application Support/YunPin/Sync/logs"

case "${1:-}" in
  install)
    if [[ $# -lt 3 || $# -gt 4 || "$2" != /* || ! -x "$2" || "$3" != /* || ! -f "$3" ||
          ( $# -eq 4 && "$4" != "--publisher-only" ) ]]; then
      echo "usage: manage-contacts-sync.sh install /absolute/sync-agent /absolute/contact-export [--publisher-only]" >&2
      exit 2
    fi
    # Check that the executable starts before registering the launch job.
    "$2" install-probe >/dev/null
    mkdir -p "$agents"
    umask 077
    mkdir -p "$logs"
    temporary="$(mktemp "$agents/.$label.XXXXXX")"
    trap 'rm -f "$temporary"' EXIT
    /usr/bin/python3 - "$label" "$2" "$3" "$logs/contacts-sync.log" "$temporary" "${4:-}" <<'PY'
import plistlib
import sys

label, agent, export, log, destination, mode = sys.argv[1:]
arguments = [agent, "contacts", "update", "--file", export, "--sync"]
if mode == "--publisher-only":
    arguments.append(mode)
with open(destination, "wb") as plist:
    plistlib.dump({
        "Label": label,
        "ProgramArguments": arguments,
        "RunAtLoad": True,
        "StartCalendarInterval": [{"Hour": 13, "Minute": 0}, {"Hour": 19, "Minute": 0}],
        "ProcessType": "Background",
        "StandardOutPath": log,
        "StandardErrorPath": log,
    }, plist)
PY
    /usr/bin/plutil -lint "$temporary"
    if launchctl print "$service" >/dev/null 2>&1; then
      launchctl bootout "$service"
    fi
    mv -f "$temporary" "$plist"
    launchctl enable "$service"
    launchctl bootstrap "$domain" "$plist"
    launchctl print "$service" >/dev/null
    echo "YunPin contacts job registered"
    ;;
  disable)
    if [[ $# -ne 1 ]]; then
      echo "usage: manage-contacts-sync.sh disable" >&2
      exit 2
    fi
    launchctl disable "$service"
    if launchctl print "$service" >/dev/null 2>&1; then
      launchctl bootout "$service"
    fi
    echo "YunPin contacts job disabled"
    ;;
  *)
    echo "usage: manage-contacts-sync.sh <install|disable>" >&2
    exit 2
    ;;
esac
