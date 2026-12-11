param(
  [string]$Mettle = "$PSScriptRoot\..\..\bin\mettle.exe",
  [string]$Clang = "C:\Program Files\LLVM\bin\clang.exe"
)

$checkers = 'core,unix,security,alpha.core,alpha.unix,alpha.security,optin.portability'
$deep = 'unroll-loops=true,widen-loops=true,mode=deep,max-nodes=10000000,max-inlinable-size=1000,ipa-always-inline-size=50,aggressive-binary-operation-simplification=true'
$configs = [ordered]@{
  'default' = @()
  'alpha' = @('-Xclang', "-analyzer-checker=$checkers")
  'deep' = @('-Xclang', "-analyzer-checker=$checkers", '-Xclang', '-analyzer-config', '-Xclang', $deep)
}

$version = (& $Clang --version | Select-Object -First 1)
Write-Output $version

foreach ($name in 'grow', 'handoff', 'clear', 'window', 'race') {
  Write-Output ""
  Write-Output "== $name"
  $found = & $Mettle check "$PSScriptRoot\$name.mettle" 2>&1 | ForEach-Object { "$_" } | Where-Object { $_ -match '^(error|warning)\[' }
  foreach ($line in $found) { Write-Output "mettle  $line" }
  foreach ($config in $configs.Keys) {
    $clangArgs = @('--analyze', '-fopenmp', '-o', 'NUL') + $configs[$config] + @("$PSScriptRoot\$name.c")
    $report = & $Clang @clangArgs 2>&1 | ForEach-Object { "$_" } | Where-Object { $_ -match 'warning:|error:' }
    if ($report) {
      foreach ($line in $report) { Write-Output ("clang   {0,-7} {1}" -f $config, ($line -replace '^.*?(warning|error):', '$1:')) }
    } else {
      Write-Output ("clang   {0,-7} nothing" -f $config)
    }
  }
}
