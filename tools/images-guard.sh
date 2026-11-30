#!/bin/sh
# tools/images-guard.sh: what `make images` checks before userland/build.sh writes the images (munch, 19 November: a bare
# `make images` left libhakios.gl.dylib out -- the window server lost its OpenGL ES bridge: white materials, stutter -- and
# overwrote the known-good system image through a hard link to win-boot/system.apfs).
#   tools/images-guard.sh "$(IMAGE_OPTS)"      exits non-zero, saying why, when the build is not to go ahead
opts=" $1 "
if [ -f userland/system.apfs ]; then
	links=$(stat -c %h userland/system.apfs)
	if [ "$links" -gt 1 ]; then
		echo "make images: userland/system.apfs has $links names (a hard link, win-boot/system.apfs?): writing it would"
		echo "  overwrite the other copy too; break the link first (copy it to the other name)"
		exit 1
	fi
fi
case "$opts" in
*" GL=1 "* | *" GL=test "*) ;;
*)
	if [ -z "$NO_GL" ]; then
		echo "make images: IMAGE_OPTS=\"$1\" has no GL=1: the window server would have no OpenGL ES bridge"
		echo "  (libhakios.gl.dylib); make images IMAGE_OPTS=\"GL=1 REST=1\", or NO_GL=1 if that is meant"
		exit 1
	fi
	;;
esac
exit 0
