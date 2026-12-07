import csv, gzip, functools
from collections import Counter, defaultdict
from library_coverage import rails, ranges
from library_abutment import rail_and_track
from qualify_cell import MACRO, describe

def table(dat,d):
 m={a[1]:a[2] for a in MACRO.finditer((dat/'cell-library.lef').read_text())}
 def model(body):
  dd=describe(body);bw,xp=rail_and_track(body);return dd['w'],dd['h'],tuple(dd['sym']),bw,tuple(sorted(xp)),tuple(rails(body,dd['w']).items())
 tar=(dat/'top').read_text().strip();target=model(m[tar]);ct=[]
 @functools.lru_cache(None)
 def candidate(mod):
  steps=[];counts=Counter()
  w,h,s,bt,ph,r=target;v,l,ns,nr,np,q=mod
  for side in ('left','right','above','below'):
   horizontal=side in ('left','right')
   for o in ('N','FN','FS','S'):
    for no in ('N','FN','FS','S'):
     v1=o in ('S','FS');f1=o in ('FN','S');v2=no in ('S','FS');f2=no in ('FN','S')
     illegal=(v1 and 'X' not in s or f1 and 'Y' not in s or v2 and 'X' not in ns or f2 and 'Y' not in ns)
     tr=dict((h-y if v1 else y,pin) for y,pin in r);sr=dict((l-y if v2 else y,pin) for y,pin in q)
     for x in (0,1):
      for y in (0,1):
       by=defaultdict(list)
       for k in range(1-l if horizontal else 1-v,h if horizontal else w):
        dx=(-v if side=='left' else w) if horizontal else k;dy=k if horizontal else (h if side=='above' else -l)
        if illegal:key='LEF_SYMMETRY'
        elif (x+w*f1)%2 not in ph or (x+dx+v*f2)%2 not in np:key='M1_MASK_X_PARITY'
        elif ((bt and ((bt=='VSS')^bool(v1*(h%2)))!=bool(y%2)) or (nr and ((nr=='VSS')^bool(v2*(l%2)))!=bool((y+dy)%2))):key='BASE_RAIL_ROW_PHASE'
        elif any(tr.get(yy+dy,pin)!=pin for yy,pin in sr.items()):key='OVERLAPPING_PG_RAIL_MISMATCH'
        else:continue
        by[key].append(k);counts[key]+=1
       for key,offs in by.items():steps.append([side,o,no,x,y,key,ranges(offs)])
  return steps,counts
 with gzip.open(d/'static-refusals.csv.gz','wt',newline='') as f:
  ww=csv.writer(f);ww.writerow('master face dut_orientation neighbor_orientation dut_x_parity dut_row_parity constraint excluded_offsets_rows_for_horizontal_faces_else_sites'.split())
  for a in csv.DictReader((dat/'neighbors.csv').open()):
   master=a['master']
   if master.startswith('BOUNDARY'):continue
   rows,counts=candidate(model(m['REF_'+master if master==tar else master]))
   ww.writerows(([master,*z] for z in rows));ct.append(dict(master=master,**counts))
 cols=['master','LEF_SYMMETRY','M1_MASK_X_PARITY','BASE_RAIL_ROW_PHASE','OVERLAPPING_PG_RAIL_MISMATCH']
 with (d/'static-refusal-counts.csv').open('w') as f:
  wr=csv.DictWriter(f,cols,restval=0);wr.writeheader();wr.writerows(ct)
