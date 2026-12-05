echo "SW-BEGIN-INFO"
uname -a
pidin info
echo "SW-END-INFO"
i=1
while [ $i -le 3 ]; do
  echo "SW-BEGIN-RUN-$i"
  /proc/boot/silicon-witness-aarch64
  echo "SW-END-RUN-$i rc=$?"
  i=$((i+1))
done
echo "SW-BEGIN-WITNESSD"
/proc/boot/witnessd-aarch64 > /dev/shmem/witnessd.log 2>&1 &
sleep 2
ls -l /dev/silicon-witness
echo "SW-BEGIN-SERVED"
cat /dev/silicon-witness
echo "SW-END-SERVED rc=$?"
echo "SW-BEGIN-SERVED2"
cat /dev/silicon-witness
echo "SW-END-SERVED2 rc=$?"
cat /dev/shmem/witnessd.log
echo "SW-END-WITNESSD"
echo "SW-ALL-DONE"
