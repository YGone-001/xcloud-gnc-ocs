# Copyright (C) 2026 by YGone


# This program is free software: you can redistribute it and/or modify
# it under the terms of the GNU Affero General Public License as published by
# the Free Software Foundation, either version 3 of the License, or
# (at your option) any later version.
#
# This program is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
# GNU General Public License for more details.
#
# You should have received a copy of the GNU General Public License
# along with this program.  If not, see <https://www.gnu.org/licenses/>.
if get_option('lic')
  cc = meson.get_compiler('c')
  liblic_access_dep = cc.find_library('lic_access', dirs:['/usr/xdev/lib'])
  libmdtp_dep = cc.find_library('mdtp', dirs:['/usr/xdev/lib'])
  libnetLib_net_dep = cc.find_library('netLib_net_cpp11', dirs:['/usr/xdev/lib'])
  libnetLib_base_dep = cc.find_library('netLib_base_cpp11', dirs:['/usr/xdev/lib'])
  libBaseLib_dep = cc.find_library('BaseLib', dirs:['/usr/xdev/lib'])
  libstdcpp_dep = cc.find_library('stdc++')
  lic_inc = include_directories('/usr/xdev/include')
  lic_deps = [liblic_access_dep, libmdtp_dep, libBaseLib_dep, libnetLib_net_dep, libnetLib_base_dep, libstdcpp_dep]
  lic_c_args = ['-DENABLE_LIC']
else
  lic_inc = []
  lic_deps = []
  lic_c_args = []
endif

libocs_sources = files('''
    ocs-context.h
    ocs-fd-path.h
    ocs-ro-path.h
    ocs-event.h
    ocs-sm.h
    ocs-init.h
    ocs-db.h
    ocs-gy-service.h
    ocs-gy-exec.h
    ocs-sms-op.h
    metrics.h
    ocs-info.h
    subscriber-info.h
    balance-info.h
    session-info.h
    reservation-info.h
    usage-info.h
    event-info.h
    billing-check.h
    reconciliation.h
    reconciliation-scanner.h
    reconciliation-history.h
    repair-engine.h
    repair-review.h
    tariff-info.h
    tariff-check.h
    session-lifecycle.h
    ocs-fault.h
    chf-context.h
    chf-identity.h
    chf-nrf.h
    chf-path.h

    ocs-init.c
    ocs-context.c
    ocs-event.c
    ocs-sm.c
    ocs-db.c
    ocs-gy-service.c
    ocs-gy-exec.c
    ocs-sms-op.c
    ocs-fault.c
    chf-context.c
    chf-identity.c
    chf-nrf.c
    chf-path.c
    ocs-fd-path.c
    ocs-ro-path.c
    metrics.c
    ocs-info.c
    subscriber-info.c
    balance-info.c
    session-info.c
    reservation-info.c
    usage-info.c
    event-info.c
    billing-check.c
    reconciliation.c
    reconciliation-scanner.c
    reconciliation-history.c
    repair-engine.c
    repair-review.c
    tariff-info.c
    tariff-check.c
    session-lifecycle.c
    ../../lib/metrics/prometheus/json_pager.c
'''.split())

libocs = static_library('ocs',
    sources : libocs_sources,
    include_directories : lic_inc,
    c_args : lic_c_args,
    dependencies : [libmetrics_dep,
                    libapp_dep,
                    libdiameter_gy_dep,
                    libdbi_dep,
                    lic_deps,
                    libsbi_dep],
    install : false)

libocs_dep = declare_dependency(
    link_with : libocs,
    dependencies : [libmetrics_dep,
                    libapp_dep,
                    libdiameter_gy_dep,
                    libdbi_dep,
                    lic_deps,
                    libsbi_dep])

ocs_sources = files('''
    app-init.c
    ../main.c
'''.split())

executable('ocsd',
    sources : ocs_sources,
    c_args : ['-DDEFAULT_CONFIG_FILENAME="@0@/ocs.yaml"'.format(xcloud_sysconfdir), '-DPRODUCT_NAME="xcloud-gnc-ocs"'] + lic_c_args,
    include_directories : [srcinc, lic_inc],
    dependencies : [libocs_dep,
                    libapp_dep,
                    libdiameter_gy_dep],
    link_args : ['-Wl,--no-as-needed',
                 libproto.full_path(),
                 '-Wl,--as-needed'],
    install_rpath : libdir,
    install : true)

# Charging integrity harness: links the production libocs and calls the real
# charging database helpers against an isolated MongoDB. Development and CI
# only — not installed and not part of the default build.
# Build with: ninja -C build ocs-charging-harness
executable('ocs-charging-harness',
    sources : files('../../misc/tools/ocs/harness/ocs-charging-harness.c'),
    include_directories : [srcinc, lic_inc],
    c_args : lic_c_args,
    dependencies : [libocs_dep],
    link_args : ['-Wl,--no-as-needed',
                 libproto.full_path(),
                 '-Wl,--as-needed'],
    build_by_default : false,
    install : false)

# Reconciliation / repair-review harness: replaces the test-only HTTP
# facilities that used to sit on the production port (synthetic review and
# scan-overlap test). Development and CI only.
# Build with: ninja -C build ocs-recon-harness
fd_proj = subproject('freeDiameter')
libfdcore_dep = fd_proj.get_variable('libfdcore_dep')

executable('ocs-diameter-peer',
    sources : files('../../misc/tools/ocs/harness/ocs-diameter-peer.c'),
    include_directories : [srcinc],
    dependencies : [libfdcore_dep],
    build_by_default : false,
    install : false)

executable('ocs-recon-harness',
    sources : files('../../misc/tools/ocs/harness/ocs-recon-harness.c'),
    include_directories : [srcinc, lic_inc],
    c_args : lic_c_args,
    dependencies : [libocs_dep],
    link_args : ['-Wl,--no-as-needed',
                 libproto.full_path(),
                 '-Wl,--as-needed'],
    build_by_default : false,
    install : false)