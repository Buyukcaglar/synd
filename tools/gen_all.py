"""Regenerate the C code of every recompiled program into gen/ (see tools/recomp.py)."""
import os
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
REF = os.path.join(ROOT, "_references", "dos")
MODULES = [
    ("SYND.EXE", "synd"),
    ("SYNDICAT/MAIN.EXE", "syn_main", "--hook", "40d2c0=1,40df10=2,40dcb0=3,401ea0=4"),
    ("SYNDICAT/INTRO.EXE", "intro"),
    ("DATADISK/MAIN.EXE", "ar_main", "--hook", "40d320=1,40de90=2,40dc30=3,401e90=4"),
    # --hook: the mission's screen update (1), view drawing (2), agent numbers (3) and finished picture (4), for the
    # widescreen view and smooth motion (src/game/wide.c); tools/find_wide.py finds them
    # the Spanish and German programs (SINTRO and GINTRO are the same files in both games)
    ("SYNDICAT/SMAIN.EXE", "syn_smain", "--hook", "40d2b0=1,40df00=2,40dca0=3,401ea0=4"),
    ("SYNDICAT/GMAIN.EXE", "syn_gmain", "--hook", "40d2b0=1,40df00=2,40dca0=3,401ea0=4"),
    ("DATADISK/SMAIN.EXE", "ar_smain", "--hook", "40d330=1,40dea0=2,40dc40=3,401e90=4"),
    ("DATADISK/GMAIN.EXE", "ar_gmain", "--hook", "40d330=1,40dea0=2,40dc40=3,401e90=4"),
    ("SYNDICAT/SINTRO.EXE", "sintro"),
    ("SYNDICAT/GINTRO.EXE", "gintro"),
    # AIL/32 sound drivers (the same files in both games), loaded and relocated by the game at run time
    ("SYNDICAT/DATA/GAMEDG.DLL", "drv_dg", "--reloc"),
    ("SYNDICAT/DATA/GAMEFM.DLL", "drv_fm", "--reloc"),
]

if __name__ == "__main__":
    only = set(sys.argv[1:])
    for exe, prefix, *extra in MODULES:
        if only and prefix not in only:
            continue
        # not isolated (-I): Capstone is often installed with "pip install --user", which -I would not see
        subprocess.check_call([sys.executable, os.path.join(ROOT, "tools", "recomp.py"),
                               os.path.join(REF, exe), prefix, os.path.join(ROOT, "gen", prefix)] + extra)
