# Durable task queue

Entire includes a small FIFO service called `queue`. It runs as UID and GID
65531 and stores its state on Ext4 in `/var/queue/state`. The image provisions
the private directory and initial empty snapshot. The service uses Webby
on TCP 8082. It starts manually, and the default firewall leaves its port closed.

## Start in QEMU

```sh
make QUEUE=1 DISK=nvme CPUS=4 services
```

As root in the guest, copy the active firewall policy with
`fw list > /root/queue-fw.conf`. Append the following rule in the editor
and apply the policy with `fw apply /root/queue-fw.conf`.

```text
allow in tcp src=10.0.2.2 state=new dport=8082
```

Run `svc start queue`. The QEMU forward binds to host loopback. Keep the
service on a trusted network. The HTTP endpoints do not authenticate callers.

```sh
curl -f -X POST http://127.0.0.1:8082/tasks/example-001
curl -f http://127.0.0.1:8082/tasks
curl -f -X DELETE http://127.0.0.1:8082/tasks/example-001
```

| Request | Result |
| --- | --- |
| `POST /tasks/ID` | `201` after durable enqueue. A retry of an ID still in the queue returns `200`. At capacity the service returns `503`. |
| `GET /tasks` | `200` with the oldest ID, or `204` if empty. Reading never removes the task. |
| `DELETE /tasks/ID` | `204` after durable removal of the head, or `409` if the head has changed or the queue is empty. |

A task is a reference to work held by the caller. Use IDs of 1–48 ASCII
letters, digits, hyphens or underscores. The service holds up to 64 pending
tasks and accepts requests without bodies. Use one consumer and globally
unique task IDs. Remove a task only after doing its work. A consumer that
dies before removal can see the task again, so work should be idempotent.
A connection failure can leave the result of a mutation unknown.

## Persistence and backup

The service writes a complete checksummed snapshot to a temporary file,
syncs it and publishes it using journaled rename. It acknowledges a mutation
only after rename succeeds. A write failure yields `503` and ends the
generation. A missing, malformed or corrupted state file prevents startup.
During `svc stop queue`, already accepted requests can complete until the
manager's five-second stop deadline.

Stop the queue and shut down the VM before copying its disk. If the VM
crashed, boot it to replay the journal and then shut it down. Export the
snapshot and restore it into a new copy of a clean Entire Ext4 template.

```sh
python3 tools/queue_backup.py export path/to/entire.img queue.backup
python3 tools/queue_backup.py restore queue.backup path/to/template.img restored.img
```

The commands refuse to overwrite their output. The restored image retains
the template's credentials and configuration. Configure the firewall again
if needed and start the queue on the restored image. Keep the backup private.

## QEMU test

Run `make DISK=nvme CPUS=4 queue-check`. The test uses disposable images and
checks enqueue and removal across abrupt VM exits, FIFO order after restore,
a request completed while stopping, an injected Ext4 write failure and broken
snapshot rejection.
