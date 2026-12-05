#!/usr/bin/env bash
# Copy a file to the QNX target's home directory: qnx-put.sh FILE
# Same WITNESS_HOST / WITNESS_PORT / WITNESS_USER / WITNESS_PASS settings as qnx-ssh.sh.
exec sshpass -p "${WITNESS_PASS:-qnxuser}" scp -P "${WITNESS_PORT:-2222}" -o StrictHostKeyChecking=no \
  -o UserKnownHostsFile=/dev/null -o PubkeyAuthentication=no -o PreferredAuthentications=password \
  -o LogLevel=ERROR "$1" "${WITNESS_USER:-qnxuser}@${WITNESS_HOST:-127.0.0.1}:"
