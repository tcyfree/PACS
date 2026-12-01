"""Release only frozen instances proven to be looping before a request was simulated."""
import os,signal
from pathlib import Path
from run_all import DEST
known={'src1_1.csv','ssdtrace-00.csv'}
old=(DEST/'config/MQSim-frozen').stat()
for proc in Path('/proc').iterdir():
 if not proc.name.isdigit():continue
 try:
  if proc.stat().st_uid!=os.getuid():continue
  binary=(proc/'exe').stat()
  if (binary.st_dev,binary.st_ino)!=(old.st_dev,old.st_ino):continue
  cwd=(proc/'cwd').resolve(strict=True)
  if not (cwd.is_relative_to(DEST/'large-inputs') or
          (len(cwd.parts)>4 and cwd.parts[1]=='tmp' and cwd.parts[2].startswith('pacs-long-sweep-'))):continue
  if cwd.name not in ('pacs-nowl','pacs-full'):continue
  hit=known.intersection(f.name for f in cwd.parent.glob('*.csv'))
  if not hit:continue
  log=(cwd/'run.log').read_text()
  if 'SSD Device preconditioning started' in log or '% progress' in log:continue
  if any(f.stat().st_size for f in cwd.glob('*/*_[12].csv')):continue
  print('retrying stalled prefill',proc.name,cwd.name,hit,flush=True)
  os.kill(int(proc.name),signal.SIGTERM)
 except (FileNotFoundError,PermissionError,ProcessLookupError):pass
