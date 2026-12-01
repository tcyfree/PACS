import json,subprocess,tempfile
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
from xml.etree import ElementTree as E
from run_all import HERE, FROZEN, DEST, hashfile, write
from itertools import islice

def verify(n,path,count,mode,pure=False):
    with tempfile.TemporaryDirectory(prefix='pacs-check-prefill-') as td:
        tmp=Path(td); tr=tmp/(n+'.csv')
        if n=='end-sector':
            tr.write_text('1 0 423788536 8 1\n100 0 423788480 64 0\n200 0 0 32 1\n')
        else:
            with path.open('rb') as f,tr.open('wb') as out:out.writelines(islice(f,count))
        cases={}
        for b in ([HERE/'MQSim-fixed-prefill'] if n=='end-sector' else
                  [(HERE/'MQSim-single-type' if pure else FROZEN/'MQSim'),HERE/'MQSim-fixed-prefill']):
            sub=tmp/b.name;(sub/n).mkdir(parents=True)
            tree=E.parse(FROZEN/'workload.xml');tree.find('.//File_Path').text=str(tr);tree.write(sub/'workload.xml')
            subprocess.run([str(b),'-i',str(DEST/'config'/(mode+'.xml')),'-w','workload.xml'],cwd=sub,
                           stdin=subprocess.DEVNULL,stdout=subprocess.DEVNULL,check=True)
            hashes=[hashfile(p) for p in sorted((sub/n).glob('*.csv'))]
            xml=E.parse(next(sub.glob('w_*.xml')))
            h=xml.find('./Host/Fixed_Prefill_Workload_Profile')
            if b.name=='MQSim-fixed-prefill':assert h is not None;xml.find('./Host').remove(h)
            assert int(xml.findtext('.//Sys_Total_Serviced_Requests'))==count
            assert xml.find('.//SSDDevice.FTL').get('Precondition_Initial_Invalid_Pages')=='15892064'
            # Compare every element and attribute, independent of formatting whitespace.
            signature=[(v.tag,(v.text or '').strip(),sorted(v.attrib.items())) for v in xml.iter()]
            cases[b.name]=(hashes,signature)
        if len(cases)==2:
            a,b=cases.values();assert a==b,(n,mode,'sample or XML mismatch')
        return {'trace':n,'requests':count,'policy':mode,'compared_binaries':list(cases),
                'four_latency_sha256':next(iter(cases.values()))[0]}

tests=[('Ali_72h_858',DEST.parent/'unused',37431),('1617_1',None,50000),('edge-mixed',None,0)]
p=HERE.parent/'mqsim-soml-read-pe300-invalid90-hm0-similar/inputs/0.2x'
with ThreadPoolExecutor(max_workers=3) as pool:
 fut=[]
 for m in ('pacs-nowl','pacs-full'):
  for n,num in [('Ali_72h_858',37431),('1617_1',50000),('stg_0',100000)]:
   fut.append(pool.submit(verify,n,p/(n+'.csv'),num,m))
  fut.append(pool.submit(verify,'end-sector',None,3,m))
 res=[f.result() for f in fut]
write(HERE/'fixed-prefill-validation.json',res)
print('passed',len(res))
