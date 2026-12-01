"""Start the four largest inputs early. Publish completed pairs atomically to the main queue."""
from concurrent.futures import ThreadPoolExecutor, as_completed
import os
from pathlib import Path
import shutil
import tempfile
import time

from run_all import DEST, FACTORS, index, references, pair


def main():
    sources,_=index()
    previous,_=references()
    out=DEST
    stage=out/'large-inputs'
    stage.mkdir(exist_ok=True)
    for n in ('config','MQSim-single-type'):
        if not (stage/n).exists(): (stage/n).symlink_to(out/n)
    names=sorted(sources,key=lambda n:sources[n]['estimated_requests'],reverse=True)[:4]
    def one(n, factor):
        target=out/'cases'/n/(factor+'x')
        if target.exists():return 'main queue owns pair'
        if shutil.disk_usage(stage).free < 14*2**30:
            return 'left in main queue'
        # Give large replays a separate scratch budget on the HDD.
        with tempfile.TemporaryDirectory(prefix='scratch-',dir=stage) as tmp:
            pair(stage,Path(tmp),n,sources[n],factor,previous)
        source=stage/'cases'/n/(factor+'x')
        target.parent.mkdir(exist_ok=True,parents=True)
        try:
            target.symlink_to(os.path.relpath(source,target.parent),target_is_directory=True)
        except FileExistsError:
            return 'main queue owns pair'
        return 'verified pair published'
    with ThreadPoolExecutor(max_workers=4) as pool:
        for factor in FACTORS:
            pending={pool.submit(one,n,factor):n for n in names}
            for job in as_completed(pending):
                try: message=job.result()
                except Exception as exc: message='deferred to main queue '+repr(exc)
                print(time.strftime('%F %T'),pending[job],factor,message,flush=True)


if __name__=='__main__':main()
