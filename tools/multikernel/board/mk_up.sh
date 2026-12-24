#!/system/bin/sh
# Started by init (vendor/etc/init/init.mk.rc) once sys.boot_completed=1.
# Brings up the multikernel spawn, hands it a shared framebuffer that the host
# displays on the eDP panel, and then stays resident as the COM21 <-> spawn
# console bridge (init restarts the whole chain if it ever exits).
cd /data/local/tmp/mk || exit 1
mkdir -p logs
exec >> logs/mk_up.log 2>&1
echo "=== mk_up start: $(date)"

mount -t multikernel none /sys/fs/multikernel 2>/dev/null
chmod 755 kerf mkbridge mkfb mkfbfeed mksend 2>/dev/null

# Drop leftovers from a previous run, otherwise they keep DRM master on card0.
pkill -x mkfb 2>/dev/null
pkill -x mkbridge 2>/dev/null
sleep 1

# Split harts 1-3 + 512MB into the pool (baseline.dtb).  Re-applying it to a live pool is not a
# no-op, so use the resulting "cpus-available" property as the marker.
if ! grep -qa cpus-available /sys/fs/multikernel/device_tree 2>/dev/null; then
	cat baseline.dtb > /sys/fs/multikernel/device_tree 2>/dev/null
	sleep 1
fi

if [ ! -e /sys/fs/multikernel/instances/spawn0 ]; then
	cat instance-create.dtbo > /sys/fs/multikernel/overlays/new
	sleep 2
fi

# ---------------------------------------------------------------- host side
# Allocate the shared frame buffer from the multikernel DMA heap and put those
# frames on the eDP panel.  mkfb prints "MKFB_PHYS=0x... MKFB_SIZE=..." once
# the allocation is done, which is what the spawn needs on its cmdline.
rm -f logs/mkfb.log
./mkfb serve 32 0 > logs/mkfb.log 2>&1 &
i=0
PHYS=""; SIZE=""; GEOM=""
while [ $i -lt 100 ]; do
	PHYS=$(sed -n 's/^MKFB_PHYS=\(0x[0-9a-fA-F]*\) .*/\1/p' logs/mkfb.log 2>/dev/null | tail -1)
	SIZE=$(sed -n 's/^MKFB_PHYS=.*MKFB_SIZE=\([0-9]*\).*/\1/p' logs/mkfb.log 2>/dev/null | tail -1)
	GEOM=$(sed -n 's/^mode \([0-9]*x[0-9]*\) .*/\1/p' logs/mkfb.log 2>/dev/null | tail -1)
	[ -n "$PHYS" ] && [ -n "$SIZE" ] && [ -n "$GEOM" ] && break
	i=$((i + 1))
	sleep 0.2
done

if [ -n "$PHYS" ] && [ -n "$GEOM" ]; then
	W=${GEOM%x*}
	H=${GEOM#*x}
	FEED=" mkfb=$PHYS,0x$(printf %x "$SIZE"),$W,$H"
	echo "shared fb: $PHYS size=$SIZE mode=$GEOM"
else
	FEED=""
	echo "mkfb: shared buffer unavailable, spawn runs without a feed"
	./mkfb pattern 86400 > logs/mkfb_fallback.log 2>&1 &
fi

# --------------------------------------------------------------- spawn side
./kerf halt 1 2>/dev/null
sleep 2
./kerf unload 1 ./Image 2>/dev/null
./kerf load 1 ./Image ./initramfs.cpio.gz \
	"earlycon=sbi keep_bootcon console=mktty0 rdinit=/init$FEED"
./kerf exec 1
sleep 3
echo "spawn0: $(cat /sys/fs/multikernel/instances/spawn0/status 2>/dev/null)"

# Keyboard handover daemon: Ctrl+Alt+M / Esc Esc / Ctrl+] toggle the USB keyboard
# between Android and the spawn console via mkbridge's socket.  It reconnects on
# demand, so starting it just before mkbridge is safe.
pkill -x mkkey 2>/dev/null
./mkkey > logs/mkkey.log 2>&1 &

echo "starting bridge"
rm -f mkbridge.sock
./mkbridge --tty /dev/ttyS1 --inst 1 --fb "$PHYS" --tee spawn_console.log -v &
BRIDGE_PID=$!

# The spawn shell prints its banner before mkbridge binds /dev/mktty, so
# those early bytes are dropped by the host driver.  Nudge the shell once
# after the bridge listens so the shared framebuffer shows the prompt.
i=0
while [ $i -lt 25 ]; do
	[ -S mkbridge.sock ] && break
	i=$((i + 1))
	sleep 0.2
done
printf '\n' | nc -U mkbridge.sock

wait "$BRIDGE_PID"
