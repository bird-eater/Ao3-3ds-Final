#!/bin/sh
# Needs devkitPro (make, 3dsxtool) plus makerom and bannertool on PATH.
set -e
make
bannertool makebanner -i cia/banner.png -a cia/audio.wav -o cia/banner.bnr
bannertool makesmdh -s "AO3 Reader" -l "Archive of Our Own client" -p "homebrew" -i cia/icon.png -o cia/icon.smdh
makerom -f cia -o ao3-3ds.cia -elf ao3-3ds.elf -rsf cia/app.rsf -icon cia/icon.smdh -banner cia/banner.bnr -exefslogo -target t
echo "Built ao3-3ds.cia  (install with FBI)"
