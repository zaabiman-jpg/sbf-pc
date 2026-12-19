"""Developer tool: list every file on a known-good disc with its size and SHA-1.
The list holds names and hashes only, no disc data. Usage: make_manifest.py disc.cue > disc_manifest.txt"""
import sys, os, hashlib
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'setup'))
import sbf_disc
d = sbf_disc.open_disc(sys.argv[1])
print("# Sega Bass Fishing (USA) MK-51006 V1.000: name size sha1")
for name, lba, size in sbf_disc.walk(d):
    h = hashlib.sha1(sbf_disc.read_file(d, lba, size)).hexdigest()
    print(f"{name} {size} {h}")
