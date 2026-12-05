#!/usr/bin/env bash
# Run a command on a QNX target. Default: the local QEMU guest started by
# boot-qemu.sh. For a board:  WITNESS_HOST=192.168.0.x WITNESS_PORT=22 qnx-ssh.sh CMD
# (WITNESS_*, not QNX_*: the SDP environment script already sets QNX_HOST.)
# Uses the demo login of QNX's quick-start and BSP images (qnxuser/qnxuser).
# Keep such targets on a private network, and change the password on anything
# that stays up.
exec sshpass -p "${WITNESS_PASS:-qnxuser}" ssh -p "${WITNESS_PORT:-2222}" -o StrictHostKeyChecking=no \
  -o UserKnownHostsFile=/dev/null -o PubkeyAuthentication=no -o PreferredAuthentications=password \
  -o LogLevel=ERROR -o ServerAliveInterval=30 "${WITNESS_USER:-qnxuser}@${WITNESS_HOST:-127.0.0.1}" "$@"
