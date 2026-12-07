"""Resource and packing defaults for the H240 full-library qualification."""
from dataclasses import asdict, dataclass
from functools import lru_cache
import json
import os
from pathlib import Path


@dataclass(frozen=True)
class CatalogSettings:
    cases_per_fixture: int
    fixture_workers: int
    innovus_cpus: int
    pegasus_processes: int
    pegasus_threads: int

    @classmethod
    @lru_cache(maxsize=1)
    def load(cls):
        settings = cls(**json.loads(Path(__file__).with_name('catalog_config.json').read_text()))
        for name, value in asdict(settings).items():
            if type(value) is not int or value < 1:
                raise ValueError(f'{name} must be a positive integer')
        return settings

    def fill_command(self):
        return ['pegasus261', '-mp', str(self.pegasus_processes),
                '-mt', str(self.pegasus_threads), 'fill.pvl']


def write_route(path):
    """Embed the configured CPU count so the published Tcl runs in standalone scratch."""
    source = Path(__file__).with_name('route_fixture.tcl')
    path.write_text(f'setMultiCpuUsage -localCpu {CatalogSettings.load().innovus_cpus}\n'
                    + source.read_text())


def require_historical_replay():
    if os.environ.get('H240_REPLAY_ARCHIVE') != '1':
        raise SystemExit('Archived experiment. For new runs use run_h240_fixture.sh --full-library. '
                         'To reproduce this historical run, set H240_REPLAY_ARCHIVE=1.')


if __name__ == '__main__':
    import sys
    if sys.argv[1:] == ['--run-fill']:
        command = CatalogSettings.load().fill_command()
        os.execvp(command[0], command)
    write_route(Path(sys.argv[1]))
