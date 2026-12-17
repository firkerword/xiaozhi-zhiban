#!/bin/sh
# eventlogd_init.sh - boot hook to start the persistent event logger once.
# Deploy to /var/upgrade/eventlogd_init.sh and call from test.sh.
BIN=/var/upgrade/eventlogd
if [ ! -x "$BIN" ]; then
    exit 0
fi
if pidof eventlogd >/dev/null 2>&1; then
    exit 0
fi
"$BIN" </dev/null >/dev/null 2>&1 &
