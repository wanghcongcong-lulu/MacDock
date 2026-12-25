"""Extract the installed layout without running the installer, then check all files."""
from pathlib import Path
import json
import runpy

root=Path(__file__).resolve().parents[1]
verify=runpy.run_path(str(root/'tools/verify_release.py'))
stage=root/'build/release_stage/MacDock'
setup=root/'dist'/verify['SETUP']
portable=root/'dist'/verify['PORTABLE']
source_check=verify['check_source'](root)
_,resources=verify['check_exe'](setup.name,setup.read_bytes())
payload,=[data for key,data in resources.items() if key[:2]==(10,201)]
files=verify['zip_files'](payload)
verify['check_layout'](files)
assert files=={p.relative_to(stage).as_posix():p.read_bytes() for p in stage.rglob('*') if p.is_file()}
portable.write_bytes(payload)
report=verify['check_dist'](stage,portable,setup)
(root/'dist/verification.json').write_text(json.dumps(dict(source=source_check,release=report),
                                                       indent=2,ensure_ascii=False),encoding='utf8')
print('Verified',report['count'],'files. Payload SHA-256',report['payload_sha256'])
