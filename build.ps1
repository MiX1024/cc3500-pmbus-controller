# 一键构建脚本：加载 ESP-IDF 环境后执行 idf.py
#
# 用法：
#   .\build.ps1              # 编译
#   .\build.ps1 -Flash COM8  # 编译并烧录
#   .\build.ps1 -Menu        # 编译并打开串口监视
param(
    [string]$Flash,
    [switch]$Menu,
    [switch]$Clean,
    [switch]$FullClean
)

$ErrorActionPreference = 'Stop'

$env:IDF_TOOLS_PATH = 'd:\ESP32\ESPIDFtools'
$py = 'd:\ESP32\ESPIDFtools\python_env\idf5.5_py3.11_env\Scripts\python.exe'
$activatePy = 'd:\ESP32\ESPIDF\v5.5.2\esp-idf\tools\activate.py'

if (-not (Test-Path $py)) {
    throw "找不到 ESP-IDF Python 环境：$py"
}

$exp = & $py $activatePy --export
. $exp

Push-Location $PSScriptRoot
try {
    if ($FullClean) {
        idf.py fullclean
    } elseif ($Clean) {
        idf.py build clean 2>$null
    }

    if ($Flash) {
        idf.py -p $Flash flash
        if ($Menu) {
            idf.py -p $Flash monitor
        }
    } else {
        idf.py build
    }
} finally {
    Pop-Location
}
