import csv, gzip, collections, functools, re
from qualify_cell import MACRO, describe
from library_abutment import rail_and_track
from library_coverage import rails, ranges

def run(s,d):
 tar=(s/'top').read_text().strip()
 m={a[1]:a[2] for a in MACRO.finditer((s/'cell-library.lef').read_text())}
 cat=list(csv.DictReader((s/'neighbors.csv').open()))
 def model(body):
  a=describe(body);w,h=a['w'],a['h'];base,phase=rail_and_track(body);pg=rails(body,w)
  opt=[]
  for o in ('N','FN','FS','S'):
   flip=o in ('S','FN');v=o in ('S','FS')
   if ('Y' not in a['sym'] and flip) or ('X' not in a['sym'] and v):continue
   lower=('VSS' if base=='VDD' else 'VDD') if base and h%2 and v else base
   ph={(p+w*flip)%2 for p in phase}
   for xp in ph:
    for yp in (0,1):
     if lower and (lower=='VSS')!=bool(yp):continue
     opt.append((o,xp,yp,tuple(sorted(((h-y if v else y),k) for y,k in pg.items()))))
  return (w,h,tuple(opt))
 @functools.lru_cache(None)
 def edge_types(master,orient):
  body=m[master];a=describe(body);w=a['w']*114;h=a['h'];flip=orient in ('FN','S');v=orient in ('FS','S')
  result=[]
  for face,key,x1,x2 in re.findall(r'EDGETYPE (TOP|BOTTOM) (CM0B_GROUP_[12]) RANGE ([\d.]+) ([\d.]+)',body):
   x1,x2=round(float(x1)*2000),round(float(x2)*2000)
   if flip:x1,x2=w-x2,w-x1
   result.append((h if (face=='TOP')!=v else 0,key,x1,x2))
  return result
 tw,th,ta=model(m[tar]);seen=collections.defaultdict(set)
 with gzip.open(d/'poses.csv.gz','rt') as f:
  for a in csv.DictReader(f):
   rel=int(a['dy_rows'] if a['side'] in ('left','right') else a['dx_sites'])
   seen[a['master'],a['side'],a['target_orient'],a['neighbor_orient'],int(a['target_x_parity']),int(a['target_y_parity'])].add(rel)
 @functools.lru_cache(None)
 def candidate(model):
  nw,nh,neighbors=model
  opt=collections.defaultdict(set)
  for side in ('left','right','above','below'):
   lateral=side in ('left','right')
   for o,x,y,tpg in ta:
    for no,nx,ny,npg in neighbors:
     for v in range(1-nh if lateral else 1-nw,th if lateral else tw):
      dx=((-nw if side=='left' else tw) if lateral else v)
      dy=(v if lateral else th if side=='above' else -nh)
      if (x+dx)%2!=nx or (y+dy)%2!=ny:continue
      tp=dict(tpg)
      if any(tp.get(yy+dy,pin)!=pin for yy,pin in npg):continue
      opt[side,o,no,x,y].add(v)
  return opt
 counts=collections.Counter();blocked_counts=collections.Counter()
 with gzip.open(d/'untested-poses.csv.gz','wt',newline='') as fp:
  w=csv.writer(fp);w.writerow('master side dut_orient neighbor_orient dut_x_parity dut_row_parity offset_unit measured_offsets unmeasured_offsets excluded_cm0b_offsets accepted_despite_edge_model'.split())
  for row in cat:
   k=row['master']
   if k.startswith('BOUNDARY'):continue
   mn='REF_'+k if k==tar else k
   for key,vv in candidate(model(m[mn])).items():
    side,o,no,x,y=key;yes=seen[(k,)+key];no_test=vv-yes
    blocked=set()
    if side in ('above','below'):
     dy=th if side=='above' else -int(row['height'])
     for yy,tk,left,right in edge_types(tar,o):
      for ny,nk,lo,hi in edge_types(mn,no):
       if yy!=dy+ny or tk==nk:continue
       blocked.update(v for v in vv if min(right,hi+v*114)>max(left,lo+v*114))
    w.writerow([k,*key,'rows' if side in ('left','right') else 'sites',ranges(sorted(vv&yes)),ranges(sorted(no_test-blocked)),ranges(sorted(no_test&blocked)),ranges(sorted(yes&blocked))])
    counts[k]+=len(no_test-blocked);blocked_counts[k]+=len(no_test&blocked)
 with gzip.open(d/'ordinary-corners-unmeasured.csv.gz','wt',newline='') as fp:
  w=csv.writer(fp);w.writerow('master corner dut_orient neighbor_orient dut_x_parity dut_row_parity dx_sites dy_rows'.split())
  for row in cat:
   k=row['master']
   if k.startswith('BOUNDARY'):continue
   nw,nh,ns=model(m['REF_'+k if k==tar else k])
   for corner,dx,dy in [('upper_left',-nw,th),('upper_right',tw,th),('lower_left',-nw,-nh),('lower_right',tw,-nh)]:
    for o,x,y,tpg in ta:
     for no,nx,ny,npg in ns:
      if (x+dx)%2==nx and (y+dy)%2==ny:
       w.writerow([k,corner,o,no,x,y,dx,dy])
 with (d/'untested-counts.csv').open('w') as f:
  w=csv.writer(f);w.writerow(['master','feasible_by_static_filters_unmeasured_poses','cm0b_excluded_unmeasured']);w.writerows((k,counts[k],blocked_counts[k]) for k in sorted(counts))
