"""Run only the separately built internal clients on private desktops."""
from pathlib import Path
import argparse, os, subprocess, uuid

def run(build, mode):
    build=build.resolve(strict=True)
    for name,flag in [('MacDockIsland','--macdock-island-offline-verify'),('MacDock','--macdock-offline-verify')]:
        binary=build/(name+'.exe')
        if b'MacDock.Offline.Seal/1' not in binary.read_bytes():
            raise RuntimeError('Internal diagnostics only. Refusing '+str(binary))
        tag='MD417_'+uuid.uuid4().hex
        cwd=build/tag
        cwd.mkdir()
        env=dict(os.environ,MACDOCK_INSTANCE_TAG=tag,MACDOCK_DISABLE_WATCHDOG='1',
                 MACDOCK_VERIFY_MODE=mode,MACDOCK_ISOLATED_FIXTURE='1')
        for key,leaf in dict(MACDOCK_DATA_DIR='data',TEMP='tmp',TMP='tmp',TMPDIR='tmp',HOME='home',
                             USERPROFILE='profile',APPDATA='profile/Roaming',LOCALAPPDATA='profile/Local',
                             XDG_CACHE_HOME='cache').items():
            path=cwd/leaf
            path.mkdir(parents=True,exist_ok=True)
            env[key]=str(path)
        result=subprocess.run([str(binary),flag],cwd=cwd,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,
                              env=env,timeout=240)
        (cwd/(name+'.log')).write_bytes(result.stdout)
        print(name,result.returncode,result.stdout.decode(errors='replace'),flush=True)
        result.check_returncode()
        if b'external_provider_attempts=0' not in result.stdout or b'exit=0' not in result.stdout:
            raise RuntimeError('Incomplete private desktop diagnostics')

if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('build',type=Path)
    parser.add_argument('--mode',choices=['smoke','stress'],default='smoke')
    args=parser.parse_args()
    run(args.build,args.mode)
