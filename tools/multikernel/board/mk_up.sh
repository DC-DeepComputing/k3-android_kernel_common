#!/system/bin/sh
# Started by init (vendor/etc/init/init.mk.rc) once sys.boot_completed=1.
# All payload and host tools ship inside /vendor so that a clean build needs
# no adb push; only runtime state (logs, socket, console log) lives in
# /data/local/tmp/mk and is created here on every boot.
RUNDIR=/data/local/tmp/mk
VENDOR_MK=/vendor/multikernel
VENDOR_BIN=/vendor/bin
mkdir -p "$RUNDIR/logs" || exit 1
# init starts this service with umask 077, but the spawn-console app
# (an unprivileged uid) has to reach mkkey.sock / mkbridge.sock in
# $RUNDIR; the sockets are 0666, so the directory only needs +x.
chmod 755 "$RUNDIR" || exit 1
cd "$RUNDIR" || exit 1
exec >> logs/mk_up.log 2>&1
echo "=== mk_up start: $(date)"

mount -t multikernel none /sys/fs/multikernel 2>/dev/null

# Drop leftovers from a previous run, otherwise they keep DRM master on card0.
pkill -x mkfb 2>/dev/null
pkill -x mkbridge 2>/dev/null
sleep 1

# Split harts 1-3 + 512MB into the pool (baseline.dtb).  Re-applying it to a
# live pool is not a no-op, so use the resulting "cpus-available" property as
# the marker.
if ! grep -qa cpus-available /sys/fs/multikernel/device_tree 2>/dev/null; then
	cat "$VENDOR_MK/baseline.dtb" > /sys/fs/multikernel/device_tree 2>/dev/null
	sleep 1
fi

if [ ! -e /sys/fs/multikernel/instances/spawn0 ]; then
	cat "$VENDOR_MK/instance-create.dtbo" > /sys/fs/multikernel/overlays/new
	sleep 2
fi

# ---------------------------------------------------------------- host side
# Allocate the shared frame buffer from the multikernel DMA heap and put those
# frames on the eDP panel.  mkfb prints "MKFB_PHYS=0x... MKFB_SIZE=..." once
# the allocation is done, which is what the spawn needs on its cmdline.
rm -f logs/mkfb.log
"$VENDOR_BIN/mkfb" serve 32 0 > logs/mkfb.log 2>&1 &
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
	"$VENDOR_BIN/mkfb" pattern 86400 > logs/mkfb_fallback.log 2>&1 &
fi

# --------------------------------------------------------------- spawn side
"$VENDOR_BIN/kerf" halt 1 2>/dev/null
sleep 2
"$VENDOR_BIN/kerf" unload 1 "$VENDOR_MK/Image" 2>/dev/null
"$VENDOR_BIN/kerf" load 1 "$VENDOR_MK/Image" "$VENDOR_MK/initramfs.cpio.gz" \
	"earlycon=sbi keep_bootcon console=mktty0 rdinit=/init$FEED"
"$VENDOR_BIN/kerf" exec 1
sleep 3
echo "spawn0: $(cat /sys/fs/multikernel/instances/spawn0/status 2>/dev/null)"

# Keyboard handover daemon: Ctrl+Alt+M / Esc Esc / Ctrl+] toggle the USB
# keyboard between Android and the spawn console via mkbridge's socket.  It
# reconnects on demand, so starting it just before mkbridge is safe.
pkill -x mkkey 2>/dev/null
"$VENDOR_BIN/mkkey" > logs/mkkey.log 2>&1 &

echo "starting bridge"
rm -f mkbridge.sock
"$VENDOR_BIN/mkbridge" --tty /dev/ttyS1 --inst 1 --fb "$PHYS" \
	--tee "$RUNDIR/spawn_console.log" -v &
BRIDGE_PID=$!

# The spawn shell prints its banner before mkbridge binds /dev/mktty, so those
# early bytes are dropped by the host driver.  Nudge the shell once after the
# bridge listens so the shared framebuffer shows the prompt.
i=0
while [ $i -lt 25 ]; do
	[ -S mkbridge.sock ] && break
	i=$((i + 1))
	sleep 0.2
done
printf '\n' | nc -U mkbridge.sock

wait "$BRIDGE_PID"
