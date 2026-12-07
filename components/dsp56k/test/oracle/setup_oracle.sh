#!/bin/sh
# The SIM56000 oracle for diff_sim.py, set up in a folder outside the
# repository (no root): Motorola's ASM56000 3.1, DSPLNK and SIM56000 (MS-DOS
# programs, bitsavers' DSPBIN_3.1 dspbin.zip) under DOSBox 0.74 (Ubuntu's
# packages, unpacked), with sim56.py beside them. Then
#   SIM56_ORACLE=<folder> make -C components/dsp56k/test diff
#
#   setup_oracle.sh <folder>
set -e
here=$(cd "$(dirname "$0")" && pwd)
dir=${1:?usage: setup_oracle.sh <folder>}
mkdir -p "$dir/dl" "$dir/tools" "$dir/dosbox"
dir=$(cd "$dir" && pwd)
cd "$dir/dl"
curl -sfL --max-time 300 -o dspbin.zip \
    http://bitsavers.trailing-edge.com/components/motorola/56000/DSPBIN_3.1/dspbin.zip
unzip -q -o dspbin.zip
cp BIN/ASM56000.EXE BIN/DSPLNK.EXE BIN/SIM56000.EXE "$dir/tools/"
apt-get download dosbox libsdl-sound1.2 libsdl-net1.2 libmikmod3 > /dev/null
for f in *.deb; do dpkg -x "$f" "$dir/dosbox"; done
cp "$here/sim56.py" "$dir/"
python3 -I "$dir/sim56.py" --selftest
echo "oracle in $dir: SIM56_ORACLE=$dir make -C components/dsp56k/test diff"
