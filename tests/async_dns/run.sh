#!/bin/sh
# Checks that DNS lookups let other tasks run (std/async with qiq's patched
# musl resolver). musl always asks the servers in /etc/resolv.conf on port
# 53, so this runs in a private user, mount, and network namespace (no root
# needed): a slow DNS server and an HTTP server on its own loopback, and a
# resolv.conf pointing at it bind-mounted over /etc/resolv.conf.
#
#   tests/async_dns/run.sh [path to qiq]
set -e
here=$(cd "$(dirname "$0")" && pwd)
qiq=${1:-$here/../../target/release/qiq}
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
echo "nameserver 127.0.0.1" > "$work/resolv.conf"
"$qiq" build "$here/lookups.qiq" -o "$work/lookups"
# The servers are stopped when the test ends, whatever its result.
unshare -rmn sh -c "
    ip link set lo up
    mount --bind '$work/resolv.conf' /etc/resolv.conf
    python3 '$here/slow_dns.py' > /dev/null 2>&1 &
    dns=\$!
    python3 '$here/web.py' > /dev/null 2>&1 &
    web=\$!
    sleep 0.5
    '$work/lookups'
    status=\$?
    kill \$dns \$web
    exit \$status
" > "$work/output"
cat "$work/output"
took=$(sed -n 's/^three lookups at once: \([0-9]*\) ms.*/\1/p' "$work/output")
if [ -z "$took" ] || [ "$took" -ge 700 ]; then
    echo "FAIL: three 0.3-second lookups took ${took:-?} ms; they should overlap" >&2
    exit 1
fi
echo "ok"
