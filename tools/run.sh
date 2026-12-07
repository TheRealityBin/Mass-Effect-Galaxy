#!/bin/sh
# Run the recompiled game. Headless by default (Xvfb + Mesa software GL); on a machine with a display, set MEG_DISPLAY=1.
#   usage:  sh tools/run.sh WORKDIR [runner options...]        e.g.  sh tools/run.sh ~/megwork --language en --max-frames 2000 --dump-frames frames
# WORKDIR is the directory given to tools/rebuild.sh. Run from a directory where ./docs may be created (saves and the language overlay go there).
W="$1"; shift
RUN="$W/build2/megrecomp-run"; [ -x "$RUN" ] || { echo "not built: $RUN (run: sh tools/rebuild.sh IPA WORKDIR)"; exit 2; }
CMD="$RUN --macho $W/app/Payload/MEGalaxy.app/MEGalaxy --report $W/gen/lift_report.csv --root $W/app/Payload/MEGalaxy.app"
if [ -n "$MEG_DISPLAY" ]; then exec $CMD "$@"; else exec xvfb-run -a -s "-screen 0 1280x1024x24" $CMD "$@"; fi
