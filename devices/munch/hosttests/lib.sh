# SPDX-License-Identifier: APSL-2.0
# Based on xiongnemo/hakios-alioth 90a291f devices/redmi-k40/hosttests/lib.sh.
# What run.sh and mutate.sh share (sourced; HERE is the hosttests directory). Nothing here writes into the repository:
# the kernel's files are laid out in a scratch directory, as committed (default) or as they are in the working tree.

HT_ROOT=$(cd "$HERE/../../.." && pwd)
HT_TESTS="psci_sleep_test gic_v3_irq_test buttons_test cpufreq_sleep_test battery_time_test"
HT_SOURCES="xnu/files/osfmk/arm64/psci_smp.c xnu/files/osfmk/arm64/psci_smp.h xnu/files/osfmk/arm64/gic_v3_irq.c
	drivers/input/hakios.buttons.c drivers/power/hakios.cpufreq.c drivers/power/hakios.battery.cpp
	xnu/files/bsd/sys/hakios.input.h xnu/files/bsd/sys/hakios.version.h"
HT_DSU_SOURCES="xnuloader/dsu_place.c xnuloader/dsu_sha256.h"
HT_CP_SOURCES="devices/munch/drivers/power/hakios.munch_cp.c devices/munch/drivers/power/hakios.munch_pd.c
	xnu/files/bsd/sys/hakios.munch_cp.h"
HT_PD_SOURCES="drivers/usb/hakios.pd_pe.c drivers/usb/hakios.pd_pe.h"
# the kernel's headers they include, each a stand-in that includes the fake kernel
HT_STUBS="mach/mach_types.h mach/vm_types.h kern/clock.h kern/cpu_number.h kern/debug.h kern/kalloc.h kern/misc_protos.h
	kern/processor.h kern/sched_prim.h kern/simple_lock.h kern/kern_types.h kern/thread_call.h kern/thread.h kern/timer_queue.h kern/locks.h
	libkern/kernel_mach_header.h libkern/libkern.h machine/atomic.h machine/machine_routines.h arm/caches_internal.h
	arm/cpu_data_internal.h arm/cpu_internal.h arm/machine_cpu.h arm/machine_routines.h arm/rtclock.h arm64/proc_reg.h
	os/atomic_private.h pexpert/pexpert.h pexpert/device_tree.h pexpert/arm64/board_config.h vm/pmap.h vm/vm_kern.h
	sys/systm.h sys/sysctl.h"
HT_IOKIT_STUBS="IOKit/IOLib.h IOKit/IOPlatformExpert.h IOKit/pwr_mgt/IOPM.h IOKit/pwr_mgt/IOPMPowerSource.h
	libkern/c++/OSBoolean.h libkern/c++/OSDictionary.h libkern/c++/OSNumber.h libkern/c++/OSSymbol.h"
HT_CC=${CC:-cc}
HT_CXX=${CXX:-c++}
HT_NICE="nice -n 19"            # (the owner's rule: keep this computer's CPU light)

ht_has_cp() {
	if [ "$1" = worktree ]; then
		test -f "$HT_ROOT/xnu/files/bsd/sys/hakios.munch_cp.h"
	else
		git -C "$HT_ROOT" cat-file -e "$1:xnu/files/bsd/sys/hakios.munch_cp.h" 2>/dev/null
	fi
}

ht_has_pd() {
	if [ "$1" = worktree ]; then
		test -f "$HT_ROOT/drivers/usb/hakios.pd_pe.c"
	else
		git -C "$HT_ROOT" cat-file -e "$1:drivers/usb/hakios.pd_pe.c" 2>/dev/null
	fi
}

ht_has_dsu() {
	if [ "$1" = worktree ]; then
		test -f "$HT_ROOT/xnuloader/dsu_place.c"
	else
		git -C "$HT_ROOT" cat-file -e "$1:xnuloader/dsu_place.c" 2>/dev/null
	fi
}

ht_has_voice_apr() {
	if [ "$1" = worktree ]; then
		test -f "$HT_ROOT/xnu/files/bsd/dev/munch_call_session.inc"
	else
		git -C "$HT_ROOT" cat-file -e "$1:xnu/files/bsd/dev/munch_call_session.inc" 2>/dev/null
	fi
}

# ht_sources DIR WHAT: the overlay's files under DIR/src; WHAT is "worktree" or a revision (HEAD, a hash ...)
ht_sources() {
	local dir=$1 what=$2 f sources=$HT_SOURCES
	if ht_has_cp "$what"; then
		sources="$sources $HT_CP_SOURCES"
	fi
	if ht_has_pd "$what"; then
		sources="$sources $HT_PD_SOURCES"
	fi
	if ht_has_dsu "$what"; then
		sources="$sources $HT_DSU_SOURCES"
	fi
	if ht_has_voice_apr "$what"; then
		sources="$sources xnu/files/bsd/sys/hakios.munch_call.h xnu/files/bsd/dev/munch_call_apr.h xnu/files/bsd/dev/munch_call_session.inc"
	fi
	for f in $sources; do
		mkdir -p "$dir/src/$(dirname "$f")"
		if [ "$what" = worktree ]; then
			cp "$HT_ROOT/$f" "$dir/src/$f" || return 1
		else
			git -C "$HT_ROOT" show "$what:$f" > "$dir/src/$f" || { echo "hosttests: $f is not in $what" >&2; return 1; }
		fi
	done
}

# ht_stubs DIR: DIR/fake/<header> for every stand-in header
ht_stubs() {
	local dir=$1 h
	for h in $HT_STUBS; do
		mkdir -p "$dir/fake/$(dirname "$h")"
		echo '#include "fakekernel.h"' > "$dir/fake/$h"
	done
	for h in $HT_IOKIT_STUBS; do
		mkdir -p "$dir/fake/$(dirname "$h")"
		echo '#include "fakeiokit.h"' > "$dir/fake/$h"
	done
}

# the compiler's flags: the sanitizers where the compiler has them (a read past a buffer fails the scenario)
ht_flags() {
	HT_SAN=()
	if echo 'int main(void) { return 0; }' | $HT_CC -fno-pie -no-pie -fsanitize=address,undefined -x c - -o "$1/.san" 2> /dev/null &&
	    ASAN_OPTIONS=detect_leaks=0 "$1/.san" 2> /dev/null; then
		HT_SAN=(-fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer)
		export ASAN_OPTIONS=detect_leaks=0:abort_on_error=0
		export UBSAN_OPTIONS=print_stacktrace=1
	fi
	# (KERNEL as the kernel's build defines it: the overlay's headers declare their kernel functions under it)
	HT_INC=(-fno-pie -no-pie -Wno-format -DKERNEL=1 -I"$1/src" -I"$1/src/xnu/files/osfmk" -I"$1/src/xnu/files/bsd" -I"$1/fake" -I"$HERE/fakekernel")
}

# ht_build DIR TEST: DIR/bin/TEST from HERE/TEST.c or .cpp (errors in DIR/TEST.errors)
ht_build() {
	local dir=$1 name=$2
	mkdir -p "$dir/bin" "$dir/obj"
	if [ -f "$HERE/$name.cpp" ]; then
		$HT_NICE $HT_CC -std=gnu11 -O1 -g "${HT_SAN[@]}" "${HT_INC[@]}" -c "$HERE/fakekernel/fakekernel.c" \
		    -o "$dir/obj/$name-fakekernel.o" 2> "$dir/$name.errors" &&
		$HT_NICE $HT_CXX -std=gnu++17 -O1 -g "${HT_SAN[@]}" "${HT_INC[@]}" "$HERE/$name.cpp" "$dir/obj/$name-fakekernel.o" \
		    -o "$dir/bin/$name" 2>> "$dir/$name.errors"
	else
		$HT_NICE $HT_CC -std=gnu11 -O1 -g "${HT_SAN[@]}" "${HT_INC[@]}" "$HERE/fakekernel/fakekernel.c" "$HERE/$name.c" \
		    -o "$dir/bin/$name" 2> "$dir/$name.errors"
	fi
}

# ht_scenarios DIR TEST: its scenarios, one a line
ht_scenarios() {
	"$1/bin/$2"
}

# ht_run DIR TEST SCENARIO: 0 passed, else failed; what it said in DIR/said
ht_run() {
	$HT_NICE timeout "${HOSTTESTS_SECONDS:-60}" "$1/bin/$2" "$3" > "$1/said" 2>&1
}
