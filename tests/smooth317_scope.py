
def legacy_worker_bytes(raw):
 import hashlib,json
 from pathlib import Path
 f=json.loads(Path('tests/fixtures/smooth317_worker_authorization.json').read_text())
 assert hashlib.sha256(raw).hexdigest()==f['new_sha256']
 s=raw.decode()
 for a,b in f['reverse_edits']:
  assert a in s,a[:80]
  s=s.replace(a,b)
 raw=s.encode()
 assert hashlib.sha256(raw).hexdigest()==f['old_sha256']
 return raw
