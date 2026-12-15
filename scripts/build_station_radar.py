import json,re
from pathlib import Path
from collections import Counter, defaultdict

ROOT=Path(__file__).resolve().parents[1] / 'cache' / 'radar' / 'by-map-captures'
OUT=Path(__file__).resolve().parents[1] / 'cache' / 'radar' / 'station-radar.json'

def parse_utility(notes, name):
    m=re.search(r'类型：([^/；\n]+)/([a-zA-Z]+)', notes or '')
    if m: return m.group(2).lower()
    text=(name or '').lower()
    if 'smoke' in text: return 'smoke'
    if 'flash' in text: return 'flash'
    if 'molotov' in text or 'incendiary' in text: return 'molotov'
    if 'he grenade' in text: return 'he'
    if 'decoy' in text: return 'decoy'
    return ''

def vec(notes, key):
    m=re.search(key+r'\s+([-0-9.]+)\s+([-0-9.]+)\s+([-0-9.]+)', notes or '')
    if not m: return None
    return [float(x) for x in m.groups()]

plans={}; latest={}; stats=Counter()
for f in ROOT.rglob('capture.json'):
    try: d=json.loads(f.read_text(encoding='utf-8'))
    except Exception: stats['bad_json']+=1; continue
    cap=d.get('capture') or {}; rp=cap.get('radar_position') or {}
    if not rp.get('valid') or rp.get('radar_x') is None or rp.get('radar_y') is None:
        stats['no_radar']+=1; continue
    plan_id=d.get('plan_id') or f.parent.name+'.json'
    cand=d.get('candidate') or {}; notes=cand.get('notes') or ''
    utility=parse_utility(notes, cand.get('name') or '')
    if not utility: stats['no_utility']+=1; continue
    captured=cap.get('captured_at') or ''
    if plan_id in latest and latest[plan_id] >= captured: continue
    latest[plan_id]=captured
    plans[plan_id]={'plan_id':plan_id,'map':d.get('map',''),'team':d.get('team',''),
        'utility':utility,'radar_x':float(rp['radar_x']),'radar_y':float(rp['radar_y']),
        'world_x':float(rp.get('x',0)),'world_y':float(rp.get('y',0)),'yaw':float(rp.get('yaw_game',0)),
        'spawn_slot':int(rp.get('spawn_slot',0) or 0),'setpos':vec(notes,'setpos'),'setang':vec(notes,'setang'),
        'captured_at':captured,'source':'capture'}
    stats[utility]+=1

maps=defaultdict(lambda: defaultdict(lambda: {'plans':{}}))
for pid,entry in plans.items():
    maps[entry['map']][entry['team']]['plans'][pid]=entry
doc={'schema':1,'source':'by-map-captures/capture.json radar_position','maps':{}}
for m,teams in sorted(maps.items()):
    doc['maps'][m]={}
    for t,v in sorted(teams.items()):
        doc['maps'][m][t]={'plans':dict(sorted(v['plans'].items()))}
OUT.write_text(json.dumps(doc,ensure_ascii=False,indent=2),encoding='utf-8')
print('captures with radar:',len(plans),'maps:',{m:{t:len(v['plans']) for t,v in teams.items()} for m,teams in maps.items()},'utility:',dict(stats))
for pid in ['bymap-dust2-6a9f45325473d2c665b837b4-t.json','bymap-dust2-6a9f45325473d2c665b83863-t.json']:
    e=plans.get(pid); print(pid, {k:e.get(k) for k in ['utility','radar_x','radar_y','yaw','setpos']} if e else None)
