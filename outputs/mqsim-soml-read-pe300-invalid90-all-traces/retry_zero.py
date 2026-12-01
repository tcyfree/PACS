from concurrent.futures import ThreadPoolExecutor,as_completed
from tempfile import TemporaryDirectory
from pathlib import Path
from run_all import DEST, FACTORS, index, references, pair, label_binary
sources,_=index()
previous,_=references()
name='ssdtrace-00'
def run(f):
    with TemporaryDirectory(prefix='ssdtrace-retry-',dir=DEST/'large-inputs') as tmp:
        record=pair(DEST,Path(tmp),name,sources[name],f,previous)
    label_binary(DEST,record,DEST/'cases'/name/(f+'x'))
    print(name,f,'verified',flush=True)
with ThreadPoolExecutor(max_workers=2) as pool:
    for job in as_completed([pool.submit(run,f) for f in FACTORS]):
        job.result()
