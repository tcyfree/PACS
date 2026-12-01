"""Publish the tested executable without replacing the inode used by active replays."""
from pathlib import Path
import os,shutil
from run_all import HERE,DEST,FROZEN,hashfile,load,write

out=DEST;folder=out/'config'
validation=load(HERE/'fixed-prefill-validation.json')
assert len(validation)==8 and all(len(x['four_latency_sha256'])==4 for x in validation)
old=hashfile(FROZEN/'MQSim');new=hashfile(HERE/'MQSim-fixed-prefill')
assert hashfile(folder/'MQSim') in (old,new)
if not (folder/'MQSim-frozen').exists():
    assert hashfile(folder/'MQSim')==old
    os.link(folder/'MQSim',folder/'MQSim-frozen')
assert hashfile(folder/'MQSim-frozen')==old
for name in ('fixed-prefill-profile.patch','fixed-prefill-validation.json','check_fixed_prefill.py','start_large.py','run_all.py'):
    shutil.copy2(HERE/name,out/name)
write(out/'simulators.json',{
    'frozen_sha256':old,'single_type_reporting_sha256':hashfile(out/'MQSim-single-type'),
    'fixed_prefill_sha256':new,'fixed_prefill_xml_marker':'./Host/Fixed_Prefill_Workload_Profile=unused',
    'reason':'The original optional preconditioning workload histogram can loop when a request ends at the last LBA. Fixed invalid-page preconditioning and the simple cache never consume this histogram. Only that unused scan is omitted; the physical prefill, NAND, arrivals and policies are unchanged.',
    'validation':'fixed-prefill-validation.json: exact equality of four sample streams and all original XML fields in six mixed-workload runs, plus two last-sector functional runs.',
    'execution':'Reused and earlier mixed runs use the frozen inode; the marked XML identifies corrected mixed runs. Single-type traces use the division-safe reporting build.'})
if hashfile(folder/'MQSim')!=new:
    tmp=folder/'MQSim.updated';shutil.copy2(HERE/'MQSim-fixed-prefill',tmp);assert hashfile(tmp)==new
    tmp.replace(folder/'MQSim')
print('activated',new)
