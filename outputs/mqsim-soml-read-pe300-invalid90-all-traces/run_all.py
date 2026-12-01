"""Replay all input files, retaining exact request statistics and compressed simulator XML."""
import argparse
from concurrent.futures import ThreadPoolExecutor, wait, FIRST_COMPLETED
from contextlib import ExitStack
import fcntl
import gzip
from hashlib import sha256
import json
import os
from pathlib import Path
import re
import resource
import shutil
from statistics import median
import subprocess
import tempfile
import time
from xml.etree import ElementTree as ET
from zipfile import ZipFile

HERE = Path(__file__).resolve().parent
WORK = Path('/home/network/Desktop/Project/PACS/MQSim/outputs')
DEST = Path('/home/HDD/Projects/PACS/MQSim/outputs') / HERE.name
WL178_DEST = DEST.parent / 'mqsim-soml-read-pe300-wl178-invalid90-all-traces'
WL178_CONFIG = WORK.parent / 'configs/wl178'
ROOT = Path('/home/HDD/abtrace/Trace')
FROZEN = WORK / 'mqsim-soml-read-pe300-invalid90-lepa-pacs-compressed/template'
PAST = WORK / 'mqsim-soml-read-pe300-invalid90-lepa-pacs-compressed-nowl'
SIMILAR = WORK / 'mqsim-soml-read-pe300-invalid90-hm0-similar'
FACTORS = {'1':1, '0.5':2, '0.2':5, '0.1':10, '0.05':20, '0.01':100}
MODES = ('pacs-nowl', 'pacs-full')
KEYS = ('average_write_latency_ms','p99_write_latency_ms','p999_write_latency_ms',
        'average_read_latency_ms','read_p99_latency_ms','read_p999_latency_ms')


def load(p):
    return json.loads(p.read_text())


def write(p, obj):
    tmp = p.with_suffix(p.suffix + '.tmp')
    tmp.write_text(json.dumps(obj, ensure_ascii=False, allow_nan=False, indent=2) + '\n')
    tmp.replace(p)


def hashfile(p):
    h=sha256()
    with p.open('rb') as f:
        for b in iter(lambda:f.read(2**20), b''):
            h.update(b)
    return h.hexdigest()


def index():
    files = load(HERE/'raw-files.json')
    profiles = {}
    for p in (WORK/'hm0-trace-similarity').glob('*.json'):
        profiles.update(load(p)['per_trace'])
    sources, empty, seen = {}, [], {}
    for directory in ('sortedTrace','24hour_200G','trace/2024'):
        # Prefer the historical underscore filename when a file has byte-identical aliases.
        for p in sorted((ROOT/directory).iterdir(), key=lambda p:('-' in p.name,p.name)):
            if p.suffix in ('.py','.zip') or not p.is_file(): continue
            if not p.stat().st_size:
                empty.append(str(p));continue
            entry=files[str(p)]
            assert (entry['size'],entry['mtime_ns']) == (p.stat().st_size,p.stat().st_mtime_ns)
            prof=profiles[p.name]
            tick=prof['timestamp_tick_ns']
            identity=(entry['sha256'],tick)
            if identity in seen:
                sources[seen[identity]]['aliases'].append(str(p)); continue
            n=p.stem
            assert n not in sources
            seen[identity]=n
            sources[n]={**entry,'path':str(p),'tick_ns':tick,'aliases':[],
                        'sort':bool(prof['timestamp_decreases']),'estimated_requests':prof['requests']}
    archive=ROOT/'sortedTrace/YCSB.zip'
    with ZipFile(archive) as z:
        for entry in z.infolist():
            if entry.is_dir():continue
            n=entry.filename
            assert re.fullmatch(r'ssdtrace-\d+', n) and n not in sources
            sources[n]={'path':str(archive),'member':n,'crc32':entry.CRC,'size':entry.file_size,'tick_ns':1,
                        'aliases':[],'sort':False,'estimated_requests':entry.file_size//33}
    return sources,empty


def references():
    old, similar = [load(d/'metrics.json') for d in (PAST,SIMILAR)]
    m,sm = [load(d/'experiment.json') for d in (PAST,SIMILAR)]
    assert m['template_sha256']==sm['template_sha256']
    previous={}
    for n,row in old['per_trace'].items():
        for f,item in row['factors'].items():
            checksum=(item['compressed_trace'] if f!='1' else m['traces'][n])['sha256']
            previous[n,f]=(PAST,checksum,item['policies'])
    for n,entry in sm['traces'].items():
        for f,item in similar['per_trace'][n]['factors'].items():
            previous[n,f]=(SIMILAR,entry['factors'][f]['sha256'],item['policies'])
    return previous,m


def devices(out, ref, previous):
    folder=out/'config';folder.mkdir(exist_ok=True)
    for name,expected in ref['template_sha256'].items():
        assert hashfile(FROZEN/name)==expected
    for name in ('MQSim','workload.xml'):
        dest=folder/name
        if not dest.exists():shutil.copy2(FROZEN/name,dest)
        expected=ref['template_sha256'][name]
        if name=='MQSim' and (out/'simulators.json').exists():
            assert hashfile(folder/'MQSim-frozen')==expected
            expected=load(out/'simulators.json')['fixed_prefill_sha256']
        assert hashfile(dest)==expected
    for name in ('MQSim-single-type','single-type-report.patch','raw-files.json','run_all.py','trace_tools.cpp','trace_tools'):
        dest=out/name
        if (HERE/name).resolve()!=dest.resolve(): shutil.copy2(HERE/name,dest)
    folder0,_,policies=previous['hm_0','0.2']
    trees=[]
    for mode in MODES:
        cfg=(folder0/policies[mode]['result_xml']).parent/'ssdconfig.xml'
        shutil.copy2(cfg,folder/(mode+'.xml'))
        tree=ET.parse(cfg)
        assert tree.findtext('.//PACS_Enabled')=='true'
        for k,v in ref['policy_options'][mode].items(): assert tree.findtext('.//'+k)==v
        tree.find('.//PACS_Use_Average_Program_Latency').text='false'
        trees.append(ET.tostring(tree.getroot()))
    assert trees[0]==trees[1]


def prepare_wl178(out):
    """Install the two calibrated device profiles and derive the replay geometry from them."""
    folder=out/'config'
    folder.mkdir(exist_ok=True)
    files={mode+'.xml': WL178_CONFIG/(mode+'.xml') for mode in MODES}
    files.update({'MQSim': HERE/'MQSim-fixed-prefill','workload.xml': FROZEN/'workload.xml'})
    hashes={name:hashfile(source) for name,source in files.items()}
    for name,source in files.items():
        target=folder/name
        if target.exists():
            if hashfile(target)!=hashes[name]:
                raise ValueError(f'{target} differs from current WL178 configuration')
        else:
            shutil.copy2(source,target)
    policies={}
    configs=[]
    for mode in MODES:
        tree=ET.parse(folder/(mode+'.xml'))
        device=tree.find('.//Device_Parameter_Set')
        policies[mode]={e.tag:e.text for e in device if e.tag.startswith('PACS_') or e.tag in
                        ('Preconditioning_Invalid_Physical_Page_Percentage','Workload_Intensity_Stats_Enabled')}
        assert policies[mode]['PACS_Enabled']=='true'
        flag=device.find('PACS_Use_Average_Program_Latency')
        assert flag.text==('true' if mode=='pacs-nowl' else 'false')
        flag.text='false'
        configs.append(ET.tostring(device))
    assert configs[0]==configs[1]
    get=lambda tag:int(device.findtext('.//'+tag))
    timings=list(map(int,device.findtext('.//Wordline_Program_Latencies').split()))
    channels,chips,dies,planes=[get(k) for k in ('Flash_Channel_Count','Chip_No_Per_Channel','Die_No_Per_Chip','Plane_No_Per_Die')]
    blocks,pages,page_size=[get(k) for k in ('Block_No_Per_Plane','Page_No_Per_Block','Page_Capacity')]
    assert len(timings)==178 and pages==3*len(timings) and page_size==16384
    assert sum(timings)==1459570*len(timings) and max(timings)==2047000
    plane_count=channels*chips*dies*planes
    op=float(device.findtext('Overprovisioning_Ratio'))
    sectors=int(plane_count*blocks*pages*(1-op))*(page_size//512)
    percent=get('Preconditioning_Invalid_Physical_Page_Percentage')
    prefill={'target_percent':percent,'planes':plane_count,'pages_per_plane':blocks*pages,
             'invalid_pages_per_plane':blocks*pages*percent//100}
    workload=ET.parse(folder/'workload.xml')
    settings={'flash_channels':channels,'chips_per_channel':chips,'dies_per_chip':dies,'planes_per_die':planes,
              'blocks_per_plane':blocks,'pages_per_block':pages,'page_capacity_bytes':page_size,
              'flash_technology':device.findtext('.//Flash_Technology'),'device_data_caching':workload.findtext('.//Device_Level_Data_Caching_Mode'),
              'independent_wordline_multiplane':device.findtext('Independent_Wordline_Multiplane')=='true',
              'logical_sectors':sectors,'pe_cycles':300,'wordline_timings':len(timings),
              'program_mean_ns':sum(timings)/len(timings),'program_min_ns':min(timings),'program_max_ns':max(timings),
              'profile_source':'Estimated from 178 source WL positions at P/E 1000, fitted to measured P/E 300 mean and maximum (40 C).'}
    subprocess.run(['c++','-O2','-std=c++17',str(HERE/'trace_tools.cpp'),'-o',str(folder/'trace_tools')],check=True)
    return {'settings':settings,'prefill':prefill,'policy_options':policies,'template_sha256':hashes}


def normalized(spec,path,den,sort_input,profile=None,out=None):
    tool=(out/'config/trace_tools') if profile else (HERE/'trace_tools')
    cmd=[str(tool),'convert',str(path),str(spec['tick_ns']),str(den),'sort' if sort_input else 'source-order']
    if profile:cmd.append(str(profile['settings']['logical_sectors']))
    if 'member' in spec:
        with subprocess.Popen(['unzip','-p',spec['path'],spec['member']],stdout=subprocess.PIPE) as z:
            proc=subprocess.run(cmd,stdin=z.stdout,capture_output=True)
            z.stdout.close()
            zrc=z.wait()
            if proc.returncode==0 and zrc: raise RuntimeError(f'archive read failed {zrc}')
    else:
        with open(spec['path'],'rb') as src: proc=subprocess.run(cmd,stdin=src,capture_output=True)
    if proc.returncode==3 and not sort_input: return normalized(spec,path,den,True,profile,out)
    if proc.returncode:raise RuntimeError(proc.stderr.decode(errors='replace'))
    meta=json.loads(proc.stdout)
    assert meta['reads']+meta['writes']>0
    assert meta['reads']+meta['writes']+meta['malformed_rows']+meta['zero_sector_rows']==meta['raw_lines']
    meta['sha256']=hashfile(path)
    return meta


def samples(path, count):
    raw=subprocess.check_output([str(HERE/'trace_tools'),'samples',str(path),str(count)],text=True)
    total,p99,p999=raw.strip().split()
    return (int(total),[int(total)/count/1e6 if count else None,
                        int(p99)/1e6 if count else None,int(p999)/1e6 if count else None])


def read_result(xml, meta, mode, profile=None):
    root=ET.parse(xml)
    flow=root.find('./Host/Host.IO_Flow')
    total=meta['reads']+meta['writes']
    for k,v in [('Sys_Total_Generate_Requests',total),('Sys_Total_Serviced_Requests',total),
                ('Total_Serviced_Write_Requests',meta['writes']),('Total_Serviced_Read_Requests',meta['reads'])]:
        assert int(flow.findtext(k))==v,(k,flow.findtext(k),v)
    assert root.findtext('.//PACS/Program_Latency_Source')==('AVERAGE' if mode=='pacs-nowl' else 'CONFIGURED')
    assert root.findtext('.//PACS/Outstanding_Programs_At_End')=='0'
    ftl=root.find('./SSDDevice/SSDDevice.FTL')
    expected_invalid=15892064
    if profile:
        prefill=profile['prefill']
        expected_invalid=prefill['planes']*prefill['invalid_pages_per_plane']
        assert int(root.findtext('.//PACS/Average_Program_Latency_ns'))==int(profile['settings']['program_mean_ns'])
    assert int(ftl.get('Precondition_Initial_Invalid_Pages'))==expected_invalid
    tx=int(root.findtext('.//SSDDevice.IO_Stream/Total_Write_Transactions'))
    assert tx==meta['write_pages'],(tx,meta)
    gc=int(ftl.get('Total_GC_Executions'))
    record={'requests_completed':total,'reads':meta['reads'],'writes':meta['writes'],'host_write_page_transactions':tx,
            'gc_executions':gc,'gc_moved_pages':round(gc*float(ftl.get('Average_Page_Movement_For_GC'))) if gc else 0}
    return record,int(flow.findtext('Total_Device_Response_Time'))


def replay(out, work, trace, name, mode, meta, profile=None):
    dest=work/mode
    dest.mkdir()
    sample_dir=dest/name
    sample_dir.mkdir()
    for idx in (0,3): (sample_dir/f'{name}_latency_{idx}.csv').symlink_to('/dev/null')
    work_xml=ET.parse(out/'config/workload.xml');work_xml.find('.//File_Path').text=str(trace)
    work_xml.write(dest/'workload.xml',encoding='utf8')
    binary=out/('config/MQSim' if profile or (meta['reads'] and meta['writes']) else 'MQSim-single-type')
    log=dest/'run.log'
    with log.open('w') as f:
        proc=subprocess.run([str(binary),'-i',str(out/'config'/(mode+'.xml')),'-w','workload.xml'],
                            cwd=dest,stdin=subprocess.DEVNULL,stdout=f,stderr=subprocess.STDOUT)
    output=log.read_text(errors='replace')
    wl_count=profile['settings']['wordline_timings'] if profile else 256
    if proc.returncode or 'Simulation complete' not in output or f'Using program latencies for {wl_count} wordlines' not in output:
        raise RuntimeError(f'{mode} exit {proc.returncode}: {output[-1600:]}')
    xml=dest/f'w_{name}_setsize4_reply_1.xml'
    record,expected_total=read_result(xml,meta,mode,profile)
    r,rlat=samples(sample_dir/f'{name}_latency_1.csv',meta['reads'])
    w,wlat=samples(sample_dir/f'{name}_latency_2.csv',meta['writes'])
    assert (r+w)%(2**64)==expected_total,(r+w,expected_total)
    record.update(latency=dict(zip(KEYS,wlat+rlat)),origin='new',simulator=binary.name,
                  latency_sum_ns={'read':r,'write':w})
    return record,xml


def pair(out,tmp,name,spec,f,previous,profile=None):
    folder=out/'cases'/name/(f+'x')
    folder.mkdir(parents=True,exist_ok=True)
    final=folder/'metrics.json'
    if final.exists(): return load(final)
    with tempfile.TemporaryDirectory(prefix='pair-',dir=tmp) as temp:
        work=Path(temp); trace=work/(name+'.csv')
        meta=normalized(spec,trace,FACTORS[f],spec['sort'],profile,out)
        prior=previous.get((name,f))
        modes={}
        for mode in MODES:
            done=folder/(mode+'.json')
            archive=folder/(mode+'.xml.gz')
            if done.exists() and archive.exists():
                record=load(done)
                assert record['input_sha256']==meta['sha256']
            else:
                if prior and prior[1]==meta['sha256']:
                    parent,_,rr=prior; case=rr[mode]; xml=parent/case['result_xml']
                    record,_=read_result(xml,meta,mode)
                    record.update(latency={k:case['latency'][k] for k in KEYS},origin='reused',simulator='MQSim',
                                  source_samples=str((parent/case['latency_samples']).resolve()))
                else:
                    record,xml=replay(out,work,trace,name,mode,meta,profile)
                dest=archive.with_suffix('.tmp')
                with xml.open('rb') as source,gzip.open(dest,'wb',compresslevel=3) as target: shutil.copyfileobj(source,target)
                dest.replace(archive)
                record.update(input_sha256=meta['sha256'],result_xml=str(archive.relative_to(out)))
                write(done,record)
                if (work/mode).exists():shutil.rmtree(work/mode)
            modes[mode]=record
        assert modes[MODES[0]]['reads']==modes[MODES[1]]['reads'] and modes[MODES[0]]['writes']==modes[MODES[1]]['writes']
        no,full=[modes[k]['latency'] for k in MODES]
        record={'input':meta,'policies':modes,'full_vs_nowl_percent':{k:100*(full[k]/no[k]-1) if no[k] else None for k in KEYS}}
        write(final,record)
        return record


def report(out,per,sources,empty,errors,start):
    rows={f:{} for f in FACTORS}
    for f in FACTORS:
        for k in KEYS:
            vals=[r[f]['full_vs_nowl_percent'][k] for r in per.values() if f in r and r[f]['full_vs_nowl_percent'][k] is not None]
            rows[f][k]={'n':len(vals),'median':median(vals) if vals else None,'lower':sum(v<0 for v in vals)}
    pairs=sum(len(r) for r in per.values())
    reused=sum(v['origin']=='reused' for r in per.values() for case in r.values() for v in case['policies'].values())
    aliases={Path(alias).stem:n for n,s in sources.items() for alias in s['aliases']}
    state={'canonical_pairs_verified':pairs,'canonical_pairs_total':len(sources)*len(FACTORS),
           'new_cases_in_verified_pairs':2*pairs-reused,'reused_cases_in_verified_pairs':reused,
           'alias_cases_covered':sum(2*len(per.get(n,{})) for n in aliases.values()),
           'complete_trace_count_with_aliases':sum(1+len(s['aliases']) for n,s in sources.items() if len(per.get(n,{}))==6),
           'nonempty_trace_count_with_aliases':len(sources)+len(aliases),'empty_files':empty,
           'active_since_epoch':start,'updated_epoch':time.time(),'failures':errors}
    write(out/'progress.json',state)
    summary={'progress':state,'factors':list(FACTORS),'aliases':aliases,'summary_unique_traces':rows,
             'per_trace':{n:{'factors':r} for n,r in per.items()}}
    write(out/'metrics.json',summary)
    lines=['# 三目录 PACS-NoWL 与 PACS-Full 回放','',
           f"按文件名计，已有 {state['complete_trace_count_with_aliases']} / {state['nonempty_trace_count_with_aliases']} 条非空 trace 完成全部六个倍率。历史复用按相同回放输入 SHA-256 和实验配置核验。重复文件名映射见 metrics.json 的 aliases。",'',
           '以下为 PACS-Full 相对 PACS-NoWL 的逐 trace 中位变化，负值表示延迟下降。字节完全相同的别名只计一次。纯写负载的读指标留空。','',
           '| 倍率 | 已配对 trace | 平均写 | 写 P99 | 写 P99.9 | 平均读 | 读 P99 | 读 P99.9 |',
           '|---|---:|---:|---:|---:|---:|---:|---:|']
    for f in FACTORS:
        vals=[rows[f][k]['median'] for k in KEYS]
        lines.append('| '+' | '.join([f+'×',str(sum(f in r for r in per.values())),*(f'{v:+.2f}%' if v is not None else '—' for v in vals)])+' |')
    p=out/'comparison.md';temp=p.with_suffix('.tmp');temp.write_text('\n'.join(lines)+'\n');temp.replace(p)
    return state


def label_binary(out, record, folder):
    """The fixed-prefill build writes its identity into each individual XML."""
    info=load(out/'simulators.json')
    for mode, item in record['policies'].items():
        if 'simulator_sha256' in item:
            continue
        with gzip.open(out/item['result_xml'],'rb') as stream:
            root=ET.parse(stream)
        if root.findtext('./Host/Fixed_Prefill_Workload_Profile')=='unused':
            path, fingerprint='config/MQSim',info['fixed_prefill_sha256']
        elif item['simulator']=='MQSim-single-type':
            path, fingerprint='MQSim-single-type',info['single_type_reporting_sha256']
        else:
            path, fingerprint='config/MQSim-frozen',info['frozen_sha256']
        item.update(simulator=path,simulator_sha256=fingerprint)
        write(folder/(mode+'.json'),item)
    write(folder/'metrics.json',record)


def main():
    ap=argparse.ArgumentParser()
    ap.add_argument('--jobs',type=int,default=22)
    ap.add_argument('--profile',choices=('wl178','wl256'),default='wl178')
    ap.add_argument('--output',type=Path)
    args=ap.parse_args()
    wl178=args.profile=='wl178'
    out=(args.output or (WL178_DEST if wl178 else DEST)).resolve();out.mkdir(exist_ok=True,parents=True)
    lock=(out/'run.lock').open('a');fcntl.flock(lock,fcntl.LOCK_EX|fcntl.LOCK_NB)
    resource.setrlimit(resource.RLIMIT_CORE,(0,0))
    path=out/'experiment.json'
    if path.exists() and load(path)['settings']['wordline_timings']!=(178 if wl178 else 256):
        raise ValueError(f'{out} belongs to a different WL geometry')
    if not path.exists() and (out/'cases').exists():
        raise ValueError(f'{out} has existing cases without their configuration manifest')
    sources,empty=index()
    if wl178:
        previous,ref={},prepare_wl178(out)
    else:
        previous,ref=references()
        devices(out,ref,previous)
    manifest={'directories':[str(ROOT/d) for d in ('sortedTrace','24hour_200G','trace/2024')],
              'sources':sources,'empty_files':empty,'interval_divisors':FACTORS,'settings':ref['settings'],
              'prefill':ref['prefill'],'policy_options':{m:ref['policy_options'][m] for m in MODES},
              'template_sha256':ref['template_sha256'],'single_type_reporting_sha256':hashfile(out/('config/MQSim' if wl178 else 'MQSim-single-type')),
              'timestamp_rule':'1 + floor((raw - minimum raw timestamp) * tick_ns / divisor); stable arrival order',
              'units':'MSRC originals 100 ns/tick. Numeric and Ali files 1 ns/tick. YCSB archive and web*_pre are replayed assuming 1 ns/tick.',
              'normalization':'Five fields used. Stable sort when timestamps decrease. Malformed and zero-sector records are counted and omitted. Original files untouched.',
              'metrics':'Mean and nearest-rank P99/P99.9 of NVMe enqueue-to-completion samples (ms). No samples of an operation means null. Binary unchanged for mixed traces; single-type binary guards two divisions only in final XML reporting.',
              'storage':'Per-case exact metrics and full compressed XML retained, along with prior sample locations for reused cases. New per-request temporary samples are released after checksum/count and total latency validation.'}
    if wl178:
        manifest['metrics']='Mean and nearest-rank P99/P99.9 from NVMe enqueue to completion (ms). All traces use the fixed-prefill simulator. Absent operation types have null metrics.'
        manifest['storage']='Fresh WL178 cases and compressed XML. Completed cases can be resumed under this manifest.'
    if path.exists():assert manifest==load(path),'input manifest changed'
    else:write(path,manifest)
    names=sorted(sources,key=lambda n:(0 if (n,'1') in previous else 1,sources[n]['size'],n))
    # Interleave independent traces and factors in small cohorts for early complete results.
    tasks=[(n,f) for i in range(0,len(names),8) for f in FACTORS for n in names[i:i+8]]
    per={};errors={};start=time.time()
    for n,f in tasks:
        p=out/'cases'/n/(f+'x')/'metrics.json'
        if p.exists():
            row=load(p)
            if (out/'simulators.json').exists():label_binary(out,row,p.parent)
            per.setdefault(n,{})[f]=row
    tasks=[(n,f) for n,f in tasks if f not in per.get(n,{})]
    report(out,per,sources,empty,errors,start)
    with tempfile.TemporaryDirectory(prefix='pacs-long-sweep-') as temp, ThreadPoolExecutor(max_workers=args.jobs) as pool:
        pending={};reserved=0
        last_report=0
        while tasks or pending:
            # Reserve space for a converted trace and its longest single-policy latency stream.
            available=shutil.disk_usage(temp).free
            budget=min(14*2**30,available+reserved-2*2**30)
            while len(pending)<args.jobs and tasks:
                idx=next((i for i,(n,f) in enumerate(tasks) if reserved+int(sources[n]['size']*1.65)+8*2**20<=budget),None)
                if idx is None:break
                n,f=tasks.pop(idx)
                weight=int(sources[n]['size']*1.65)+8*2**20
                job=pool.submit(pair,out,Path(temp),n,sources[n],f,previous,ref if wl178 else None);pending[job]=(n,f,weight);reserved+=weight
            if not pending: raise RuntimeError('insufficient scratch space for remaining cases')
            completed,_=wait(pending,timeout=25,return_when=FIRST_COMPLETED)
            for job in completed:
                n,f,weight=pending.pop(job);reserved-=weight
                try:
                    row=job.result()
                    if (out/'simulators.json').exists():label_binary(out,row,out/'cases'/n/(f+'x'))
                    per.setdefault(n,{})[f]=row
                except Exception as exc:errors[n+'@'+f]=repr(exc);print('FAILED',n,f,repr(exc),flush=True)
            if time.time()-last_report>=25 or not (tasks or pending):
                state=report(out,per,sources,empty,errors,start);last_report=time.time()
                print(time.strftime('%F %T'),state['canonical_pairs_verified'],'/',state['canonical_pairs_total'],
                      'pairs verified;',len(pending),'running;',len(errors),'failures',flush=True)
    if errors:raise SystemExit(1)


if __name__=='__main__':main()
