#!/bin/sh
# Soak test for long conversation sessions (user crash 2026-11-13: "import data area exhausted" after a long play session).
# Plays several conversations back to back in ONE run, tapping through each, and prints host-object counts at the end.
#   usage: sh tools/conv_soak.sh WORKDIR [FRAMES]
W="$1"; FRAMES="${2:-40000}"; HERE="$(cd "$(dirname "$0")" && pwd)"
# Spaced so each conversation ends before the next starts: starting one over an active conversation crashes the game
# itself (cnvSetContinueState dereferences a missing reply line), which the game never does.
NAMES="mej_porter mej_t1miranda mej_hendricks mej_c1miranda"
EV=""; f=4300
for N in $NAMES; do EV="$EV --eval $f:cnvStartConversation(\"$N\");"; f=$((f+9000)); done
INJ=""; f=5400; i=0
while [ $f -lt "$FRAMES" ]; do
  case $((i%6)) in 2) P="440,195";; 5) P="440,125";; *) P="440,272";; esac
  INJ="$INJ;$f:click:$P"; f=$((f+120)); i=$((i+1))
done
INJ="${INJ#;}"
MEG_OBJ_STATS=1 sh "$HERE/run.sh" "$W" --language en --max-frames "$FRAMES" $EV --inject "$INJ"
