# SSH service console

Entire runs a key-authenticated SSH endpoint on TCP port 8022. The
`operator` account can list, inspect, start, stop and restart managed
services. It runs under a dedicated service UID with an explicit
`manage=services` grant in the root-owned manifest. The enrolled
operator key is therefore an administrative credential for all services.
The endpoint has one active connection and one session channel. It
provides a restricted service console with no PTY, general-purpose
shell, file transfers or SSH forwarding.

The daemon uses wolfSSH and wolfCrypt with P-256 host and operator keys,
P-256 ECDH and AES-128-GCM. It requires a working x86 hardware random
source. The service is disabled at boot by default, and the default
firewall does not admit new connections to it.

## Provision a QEMU image

Build a dedicated locked Ext4 image and keep QEMU stopped while
provisioning it. Use OpenSSL 3, OpenSSH and e2fsprogs on the host.

```sh
make BUILD_DIR=build/managed-ssh LOCK_ROOT=1 all
umask 077
mkdir ssh-keys
ssh-keygen -t ecdsa -b 256 -m PEM -N '' -f ssh-keys/host
ssh-keygen -t ecdsa -b 256 -f ssh-keys/operator
openssl ec -in ssh-keys/host -param_enc named_curve -outform DER -out ssh-keys/host.der
test -s ssh-keys/host.der
python3 -c 'import base64, pathlib; p = pathlib.Path("ssh-keys"); (p / "operator.blob").write_bytes(base64.b64decode((p / "operator.pub").read_text().split()[1], validate=True))'
awk '{print "[127.0.0.1]:8022", $1, $2}' ssh-keys/host.pub > ssh-keys/known_hosts
```

Append an inbound TCP rule to the stock firewall, and request automatic
SSH startup. Run these commands from the repository root against a
fresh image.

```sh
awk '$1 == "ssh" { sub(/start=manual/, "start=auto") } { print }' src/etc/services.conf > ssh-keys/services.conf
cp src/etc/firewall.conf ssh-keys/firewall.conf
printf '\nallow in tcp state=new dport=8022\n' >> ssh-keys/firewall.conf

image=build/managed-ssh/ext4/entire-locked.img
chmod 600 "$image"
debugfs -w -f /dev/stdin "$image" <<'DEBUGFS'
write ssh-keys/host.der /etc/ssh-host.der
sif /etc/ssh-host.der uid 65530
sif /etc/ssh-host.der mode 0100400
write ssh-keys/operator.blob /etc/ssh-operator.pub
sif /etc/ssh-operator.pub uid 0
sif /etc/ssh-operator.pub mode 0100644
rm /etc/services.conf
write ssh-keys/services.conf /etc/services.conf
sif /etc/services.conf uid 0
sif /etc/services.conf mode 0100644
rm /etc/firewall.conf
write ssh-keys/firewall.conf /etc/firewall.conf
sif /etc/firewall.conf uid 0
sif /etc/firewall.conf mode 0100600
DEBUGFS
make BUILD_DIR=build/managed-ssh LOCK_ROOT=1 SSH=1 services
```

The launcher binds the forwarded port on host loopback. Keep the image and
the host private key restricted to the administrator. The operator private
key stays on the client. To replace the authorized key or rotate the host
key, stop the VM, update the corresponding file and preserve its owner and
mode. Distribute the replacement host fingerprint out of band before
connecting to the new key.

From a second terminal:

```sh
ssh -T -p 8022 -i ssh-keys/operator -o IdentitiesOnly=yes \
  -o StrictHostKeyChecking=yes -o UserKnownHostsFile=ssh-keys/known_hosts \
  operator@127.0.0.1 'svc list'
```

Omit the final command to open the service console. It accepts
`svc list` and `svc status|start|stop|restart NAME`, plus `exit`.
Changes return once accepted by the manager. Use `svc status NAME` to
check the resulting state and PID. An incomplete handshake has a 15-second
deadline, and the authenticated console closes after 60 seconds.

## Regression tests

`make ssh-check DISK=nvme` runs the OpenSSH client against disposable locked
guests on 1–32 CPUs. Select one CPU count with `SSH_TEST_CPUS=4`.
On macOS, use `./build_macos.sh ssh-check` with Homebrew OpenSSL 3.
The tests use disposable keys and verify credential rejection, host-key
pinning, the restricted command surface and the Queue service lifecycle.
