# Network approval for Terminal9 panes

Terminal9 starts each shell in a separate Linux network namespace. Child and
background processes inherit it. For a new outbound destination, Terminal9
shows the protocol, numeric IP, port (for TCP/UDP), and pane ID. Decline or
press **Esc** to block it. **Approve…** opens a masked sudo password dialog;
**Esc there also cancels**, even after you've started typing. This applies to
Terminal9's prompts, not to password prompts implemented by other programs.

The first packets wait for the decision. Only a root-confirmed approval releases
them. Cached sudo credentials and passwordless sudo are not accepted by the
approval UI. No password is sent to the network broker. An approval covers
that exact destination in that pane, not a whole hostname or the other panes.
Closing the pane revokes its permissions, even if a background process survives.
The pane ID displayed at shell startup matches the approval prompt.

## Install manually (Debian 13, systemd)

**The project does not activate the broker automatically.** Until the broker
and its entry helper are installed, this build refuses to start an unprotected
shell. Other applications and existing Terminal9 processes are not changed.

Install dependencies, then build as your regular user in the project directory:

```sh
sudo apt install build-essential pkg-config libgtk-3-dev libvte-2.91-dev libgnutls28-dev \
  python3-gi gir1.2-gtk-3.0 python3-netfilterqueue nftables iproute2 passt libcap2-bin sudo \
  bubblewrap python3-cryptography util-linux
make terminal9 network/enter
```

Review the broker and `network/enter.c` before the privileged install. Use a
trusted checkout and build, not an unreviewed binary. Then run:

```sh
sudo make install-network
sudo systemctl daemon-reload
sudo systemctl enable --now terminal9-network.socket
systemctl status terminal9-network.socket
/usr/sbin/getcap /usr/libexec/terminal9-network/enter
./terminal9
```

`getcap` should report `cap_sys_admin=ep` on the **installed, root-owned**
`enter` executable only. This small launcher obtains a namespace descriptor
from the root broker, enters that namespace, drops its capabilities, closes
inherited descriptors, then executes the shell as the caller. Do not grant
capabilities to a checkout, interpreter, or shell. No passwordless sudo rule
should be added. Use `sudo make install` separately if you also want the
terminal executable and shell integration installed under `/usr/local`.

From inside a pane, `terminal9-networkctl disable` immediately turns off approval
prompts for that pane and its children. `terminal9-networkctl enable` restores
approval, starting with an empty destination list. Both changes request fresh
sudo authentication; Esc cancels. `terminal9-networkctl status` requires no
password. Other panes remain protected, new panes start protected, and closing
the pane discards its override. The broker stays running. To remove the
privileged component, remove its installed file
capability (`sudo setcap -r /usr/libexec/terminal9-network/enter`) before
uninstalling the helpers and units.

## Boundaries and troubleshooting

- The policy covers **direct outbound IP traffic**, including loopback and
  direct DNS packets. It does not mediate Unix-domain sockets, requests made by
  unrelated host services on a program's behalf, or processes already running
  elsewhere. A root administrator is trusted; this is not a general-purpose
  security sandbox.
- TCP, UDP, ICMP and ICMPv6 are supported. Unrecognized protocols, unsupported
  fragments and extension headers are dropped rather than passed unfiltered.
  Kernel neighbor discovery for the private virtual link and replies to
  tracked flows are not new destination approvals. Inbound port forwarding
  is disabled. `localhost` is pane-local, not the host's loopback interface.
- Unanswered requests expire after 45 seconds. Declined destinations are
  suppressed for five seconds to avoid repeated retry prompts. Some clients
  may time out sooner and need to retry.
- The bridge requires `/dev/net/tun`, a usable host route, and Linux network
  namespace, nftables and NFQUEUE support. A DNS configuration that points to
  a host loopback-only stub may need a reachable resolver. Broker failures do
  not fall back to the host network. Check `journalctl -u 'terminal9-network@*'`
  for startup errors.
- A new pane waits for its default routes. Run `ip -4 route get 208.80.153.224`
  to check the IPv4 route without sending packets. A router that also serves
  DNS is reached at its real address, not redirected to host loopback. Since
  pasta is a userspace transport bridge, a traceroute from a pane is not a
  reliable map of the physical hops from the host.
- Firewall rules are created **inside each pane's private network namespace**.
  The broker does not replace the host firewall. The `.deb` already in the
  checkout is not an installer for this new broker.

## Tests without host installation

`make test` and `python3 tests/network_askpass.py` cover the history unlock and
masked network password prompt. With the network dependencies above, run
`sh tests/network-isolated.sh` to exercise real kernel packets, approvals and
revocation using private user, network and mount namespaces. On an X11 test
desktop, `sh tests/network-isolated.sh --desktop` additionally runs the actual
VTE shell and GTK approval flow. The desktop test substitutes a synthetic sudo
provider **only inside the disposable mount namespace**. It never asks for a
real password or installs a host service.
