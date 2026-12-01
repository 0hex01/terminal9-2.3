#!/bin/sh
# Root only inside disposable namespaces. This never touches the host firewall.
set -eu
cd "$(dirname "$0")/.."
exec /usr/bin/unshare -Urnm --propagation private /bin/sh -ec '
mount -t tmpfs tmpfs /run
/usr/sbin/ip link set lo up
/usr/sbin/ip link add uplink type dummy
/usr/sbin/ip addr add 192.0.2.10/24 dev uplink
/usr/sbin/ip link set uplink up
/usr/sbin/ip route add default via 192.0.2.1
# A local synthetic router, distinct from host loopback; never contact the LAN.
/usr/sbin/ip addr add 192.0.2.1/32 dev lo
if [ "${1:-}" = --sandbox ]; then
    mount -t tmpfs tmpfs /usr/libexec
    mkdir -p /usr/libexec/terminal9-network
    install -m755 network/pane-command /usr/libexec/terminal9-network/
    exec /usr/bin/python3 tests/sandbox_network.py
fi
if [ "${1:-}" = --desktop ]; then
    mount -t tmpfs tmpfs /usr/libexec
    mkdir -p /usr/libexec/terminal9-network
    install -m755 network/enter /usr/libexec/terminal9-network/enter
    for name in askpass approve; do install -m755 "network/$name.py" "/usr/libexec/terminal9-network/$name"; done
    install -m755 tests/network_test_sudo.py /run/test-sudo
    mount --bind /run/test-sudo /usr/bin/sudo
    exec /usr/bin/python3 tests/network_desktop_sandbox.py
fi
exec /usr/bin/python3 tests/network_isolated.py' sh "$@"
