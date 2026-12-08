import re
import klayout.db as db

def fix_flanks(text,positions,geo,target):
 placed=positions.copy();changes=[]
 def bounds(p):
  m,x,y,o=p;_,w,h=geo.outline(m,o);return db.Box(x,y,x+w,y+h)
 def editable(i):return i.startswith(('FILLER_','od_retile_','OD_RETILE_')) and placed[i][0].startswith('FILL')
 for issue in geo.conflicts(placed,target):
  ti,other,side=issue['tap'],issue['neighbor'],issue['side']
  if other not in placed:continue
  tb=bounds(placed[ti]);left=side=='left';gx=tb.left-228 if left else tb.right;gy=tb.bottom
  gz=db.Box(gx,gy,gx+228,gy+480);guard='guard_final_'+ti+'_'+side
  if guard in placed:continue
  occ={i for i,v in placed.items() if gz.overlaps(bounds(v))}
  moved=None
  if placed[other][0]==target:
   m,x,y,o=placed[other];dx=-228 if left else 228;new=(m,x+dx,y,o)
   occ|={i for i,v in placed.items() if bounds(new).overlaps(bounds(v))}
   occ.discard(other);moved=(other,new)
  elif not editable(other):continue
  if any(not editable(i) for i in occ):continue
  if moved:
   i,new=moved
   text,n=re.subn(r'^(- '+re.escape(i)+r' [^;]*?\+ (?:FIXED|PLACED) \( )'+str(x)+' '+str(y)+r'( \) '+o+r'\b)',lambda z:z[1]+f'{new[1]} {y}'+z[2],text,flags=re.M)
   if n!=1:raise ValueError(i)
   placed[i]=new
  for i in sorted(occ):
   text,n=re.subn(r'^- '+re.escape(i)+r' [^;]*;\n','',text,flags=re.M)
   if n!=1:raise ValueError(i)
   del placed[i]
  orient=placed[ti][3];filler='FILL2BWP240H8P57PDSVT'
  text=text.replace('END COMPONENTS',f'- {guard} {filler} + SOURCE DIST + FIXED ( {gx} {gy} ) {orient} ;\nEND COMPONENTS')
  text=re.sub(r'^COMPONENTS (\d+) ;',lambda z:f'COMPONENTS {int(z[1])+1-len(occ)} ;',text,flags=re.M)
  placed[guard]=(filler,gx,gy,orient)
  changes.append(dict(tap=ti,side=side,previous=other,original_gap_nm=issue['gap_nm'],guard=guard,removed=sorted(occ),moved=moved))
 return text,changes
