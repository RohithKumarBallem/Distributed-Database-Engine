"""Turn AASLD chunk metadata into SQL for the ddb shell (integer columns only).

  guidelines(gid, n_chunks)
  chunks(cid, gid, section, level, chars, words)

Usage: aasld_to_sql.py chunks_metadata.json > aasld.sql
"""
import json
import sys
from collections import Counter

chunks = json.load(open(sys.argv[1]))
gid = {f: i for i, f in enumerate(sorted({c["metadata"]["file_id"] for c in chunks}))}
per_doc = Counter(gid[c["metadata"]["file_id"]] for c in chunks)
print("CREATE guidelines gid,n_chunks gid")
print("CREATE chunks cid,gid,section,level,chars,words cid")
for g, n in sorted(per_doc.items()):
    print(f"INSERT INTO guidelines VALUES ({g}, {n})")
for c in chunks:
    m = c["metadata"]
    print(f"INSERT INTO chunks VALUES ({c['index']}, {gid[m['file_id']]}, {m.get('section_index', 0)}, "
          f"{m.get('level', 0)}, {len(c['text'])}, {len(c['text'].split())})")
