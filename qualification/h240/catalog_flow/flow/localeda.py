"""Run the two Innovus passes in private node-local scratch, then publish their evidence."""
import os,shutil,tempfile,subprocess,sys
from pathlib import Path


def main():
    os.umask(0)
    group=Path.cwd()
    driver=Path(__file__).with_name('qualification_native.sh')
    mode,jobs=sys.argv[1:3]
    if mode!='innovus':
     sys.exit(subprocess.call(['bash',str(driver),mode,jobs]))
    job=(group/jobs).read_text().strip()
    if not job or '\n' in job or '/' in job:raise ValueError('expected one fixture')
    target=group/job
    if (target/'placed.gds').exists() or (target/'routed.gds').exists():raise ValueError('output exists')
    with tempfile.TemporaryDirectory(prefix='t7gen-nine-innovus-') as temp:
     root=Path(temp);d=root/job;d.mkdir()
     for n in ('surround.tcl','top','leaves.gds','cell-library.lef','library_integration.tcl','boundary_abutment.tcl','tap_fixture.tcl','route_fixture.tcl'):
      shutil.copyfile(group/n,root/n)
     for n in ('placement-probes.v','probe.v','qualification.tcl','frozen-placement.def'):
      if (target/n).is_file():shutil.copyfile(target/n,d/n)
     (root/'jobs').write_text(job+'\n')
     code=subprocess.call(['bash',str(driver),'innovus','jobs'],cwd=str(root))
     # Publish the final stream last so a dependent reader sees the complete DEF and logs.
     keep=('fixture.mmmc','fixture.sdc','placement-build.log','fixture.log','innovus.log','innovus.cmd','prefill.def','frozen-placement.def','integration-route.v','boundary-contacts.tsv','integration-taps.rpt','T7GEN_CONTEXT.welltap.rpt','MGEN_CONTEXT.welltap.rpt','swaps-before.txt','swaps-after.txt','tap-after.txt','tap-before.txt','placement-build.rpt','placement.rpt','connectivity.rpt','fixture.def','placed.gds','routed.def','routed.gds')
     for n in keep:
      if (d/n).is_file():
       pending=target/(n+'.copying');shutil.copyfile(d/n,pending);pending.replace(target/n)
    sys.exit(code)


if __name__ == '__main__':
    main()
