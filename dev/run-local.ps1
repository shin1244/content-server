# Run the server against the local DB/Redis (does not touch content-server.vcxproj.user).
#   .\dev\run-local.ps1            -> x64\Debug
#   .\dev\run-local.ps1 Release    -> x64\Release (use this for load tests)

param([string]$Config = 'Debug')

$exe = Join-Path $PSScriptRoot "..\x64\$Config\content-server.exe"
if (-not (Test-Path $exe)) { throw "build first: $exe" }

$env:SERVER_DB_DSN    = 'host=127.0.0.1 port=5432 dbname=content_dev user=content_dev password=content_dev'
$env:SERVER_REDIS_URL = 'tcp://127.0.0.1:6379'

& $exe
