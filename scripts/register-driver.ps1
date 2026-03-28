param(
    [string]$DllPath = "..\build-asio\Release\WabAsio130.dll"
)

$fullPath = Resolve-Path $DllPath -ErrorAction Stop
Write-Host "Registering: $fullPath"
Start-Process -FilePath "regsvr32.exe" -ArgumentList "/s `"$fullPath`"" -Verb RunAs -Wait
Write-Host "Done."
