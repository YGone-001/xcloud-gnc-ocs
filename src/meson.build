srcinc = include_directories('.')

# 版本串取值优先级：
#   1) meson 选项 -Dpackage_version=...（显式传入纯版本号）
#   2) 最近 git tag（git describe --tags --abbrev=0）
#   3) 回退项目版本（v2.8.0）
package_version = get_option('package_version')
if package_version == ''
    if git.found()
        if meson.version().version_compare('>=0.47.0')
            git_tag = run_command('git', ['describe', '--tags', '--abbrev=0'], check: false)
        else
            git_tag = run_command('git', ['describe', '--tags', '--abbrev=0'])
        endif
        if git_tag.returncode() == 0
            package_version = git_tag.stdout().strip()
        endif
    endif
endif
if package_version == ''
    package_version = 'v' + meson.project_version()
endif

version_conf = configuration_data()
version_conf.set_quoted('XCLOUD_VERSION', package_version)
configure_file(output : 'version.h', configuration : version_conf)

subdir('ocs')
