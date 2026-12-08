"""Read connectivity and router markers from fixture evidence."""
import re

VOLTAGE_NOTICE = 'IO_CONNECT_CORE_NET_VOLTAGE_IS_CORE:WARNING'


def routing_result(work):
    log = (work / 'fixture/fixture.log').read_text()
    counts = re.findall(r'#Total number of DRC violations =\s*(\d+)', log)
    if not counts:
        raise ValueError('detailed router DRC count missing')
    connected = 'Found no problems or warnings.' in (work / 'fixture/connectivity.rpt').read_text()
    return dict(connected=connected, router_drc=int(counts[-1]))
