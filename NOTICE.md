# Third-party attributions

This project is licensed under the GNU Affero General Public License
v3.0 — see [LICENSE](LICENSE) — because parts of it are derived from
work that was already under AGPL-3.0:

## headunit — by Trevelopment / Bryan Adams et al.

* Upstream:  https://github.com/Trevelopment/headunit
* License:   GNU Affero General Public License v3.0 (same terms as
             this project's [LICENSE](LICENSE))

Portions of this project's code and the vendored CMU D-Bus proxies
were copied verbatim or adapted from that repository. Derived source
files carry an `SPDX-License-Identifier: AGPL-3.0-or-later` header
and a back-reference to the upstream.

## Natural Earth — country borders

* Source:    https://www.naturalearthdata.com/ (admin-0 countries,
             1:10m, version 5.1.2)
* License:   public domain

`resources/speed_limit/countries.bin` (the country lookup behind the
speed-limit unit and the traffic-sign camera's country) is generated
from this data by `mazda/tools/mkcountries.py`; how to regenerate it is
in [docs/speed_limit.md](docs/speed_limit.md). Made with Natural Earth.

## License compatibility note

AGPL-3.0 is copyleft: any derivative work must also be licensed
under AGPL-3.0 (or a later compatible version), and the corresponding
source must be made available to users who interact with the software
over a network. Keeping this repository public satisfies that.
