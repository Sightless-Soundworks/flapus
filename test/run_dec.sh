#!/bin/sh
# Encodes the test clips with flapus, decodes each file with opusdec and with flapus, and
# compares every sample (16-bit with dither, without dither, float, other rates).
# Usage: run_dec.sh   (OPUSDEC overrides the reference path; FLAPUS the flapus binary,
# default ../flapus; PYTHON the Python interpreter). Needs the clips of grid.sh.
REF=${OPUSDEC:-opusdec}
FLAPUS=${FLAPUS:-../flapus}
PYTHON=${PYTHON:-$(command -v python3 || echo python)}
mkdir -p out
n=0
while read -r w opts; do
   n=$((n+1))
   $FLAPUS -s -f --serial 1 $opts $w out/dec_$n.opus || continue
   for d in "" "--no-dither" "--float" "--rate 48000" "--rate 22050"; do
      $REF --quiet $d out/dec_$n.opus out/dec_ref.wav 2>/dev/null
      $FLAPUS -s -f $d out/dec_$n.opus out/dec_mine.wav
      echo "$w $opts | ${d:-default}: $($PYTHON ../tools/pcmcmp.py out/dec_mine.wav out/dec_ref.wav)"
   done
done <<EOF
st44.wav --bitrate 6
st44.wav --bitrate 12 --speech
st44.wav --bitrate 24
st44.wav --bitrate 64
st44.wav --bitrate 128 --framesize 2.5
st44.wav --bitrate 256 --framesize 120
st44.wav --expect-loss 25 --bitrate 20
st48.wav --bitrate 96
mono16.wav --bitrate 12
mono8.wav --bitrate 8
ext/st96000.wav --bitrate 48
ext/ch6.wav --bitrate 192
ext/ch8.wav --bitrate 256
EOF
