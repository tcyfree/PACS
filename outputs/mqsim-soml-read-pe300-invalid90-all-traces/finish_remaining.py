"""Finish omitted pairs after the first coordinator releases its checkpoint."""
import fcntl
import os
from run_all import HERE,DEST

with (DEST/'run.lock').open('a') as lock:
    fcntl.flock(lock,fcntl.LOCK_EX)
os.execv('/usr/bin/python3',['python3','-u',str(HERE/'run_all.py'),'--jobs','22','--output',str(DEST)])
