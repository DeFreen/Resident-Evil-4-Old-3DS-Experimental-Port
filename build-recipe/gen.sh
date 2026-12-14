#!/bin/bash
# Record the Dreamcast build's commands for the release recipe + 3DS overrides.
cd /home/claude/lamb2k/re4dc && export RE4DC_KOS_BASE=/home/claude/kos RE4DC_KOS_CC_BASE=/home/claude/fakedc RE4DC_ARM_BASE=/home/claude/fakedc RE4DC_KOS_PORTS=/home/claude/kos-ports RE4DC_CCACHE=0 RE4DC_DC_TOOLS_BASE=/home/claude/fakedc
rm -f /home/claude/fakedc/log.txt; rm -rf /home/claude/fakedc/obj
ASSETS=/home/claude/assets/re4dc-assets OBJDIR=/home/claude/fakedc/obj OUT=/home/claude/fakedc/out JOBS=8 timeout 1500 bash port/dreamcast/tools/d367/build-r21.sh $(cat /home/claude/fakedc/recipe.txt) $(cat /home/claude/fakedc/recipe-3ds.txt) -k > /home/claude/fakedc/make.log 2>&1
echo rc=$?; grep -E "\*\*\*" /home/claude/fakedc/make.log | sort | uniq -c | head; grep -oE "[^ ]+\.S\b" /home/claude/fakedc/log.txt | sort -u
python3 /home/claude/arm/xlate.py
