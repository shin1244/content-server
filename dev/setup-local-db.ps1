# Create the local dev database and apply dev/schema.sql.
#   role/db : content_dev / content_dev (password: content_dev, local only)
# Asks for the postgres superuser password once; it is only kept in this process.

param([string]$PgBin = 'C:\Program Files\PostgreSQL\17\bin')

$ErrorActionPreference = 'Stop'
$psql = Join-Path $PgBin 'psql.exe'
if (-not (Test-Path $psql)) { throw "psql not found: $psql" }

function Invoke-Psql([string]$User, [string]$Db, [string[]]$Rest) {
    $out = & $psql -h 127.0.0.1 -U $User -d $Db -v ON_ERROR_STOP=1 -tA @Rest
    if ($LASTEXITCODE -ne 0) { throw "psql failed ($User@$Db)" }
    return $out
}

$secure = Read-Host 'postgres superuser password' -AsSecureString
$bstr = [Runtime.InteropServices.Marshal]::SecureStringToBSTR($secure)
try {
    $env:PGPASSWORD = [Runtime.InteropServices.Marshal]::PtrToStringBSTR($bstr)

    if ((Invoke-Psql postgres postgres @('-c', "SELECT 1 FROM pg_roles WHERE rolname = 'content_dev'")) -ne '1') {
        Invoke-Psql postgres postgres @('-c', "CREATE ROLE content_dev LOGIN PASSWORD 'content_dev'") | Out-Null
        Write-Host 'created role content_dev'
    }
    if ((Invoke-Psql postgres postgres @('-c', "SELECT 1 FROM pg_database WHERE datname = 'content_dev'")) -ne '1') {
        Invoke-Psql postgres postgres @('-c', 'CREATE DATABASE content_dev OWNER content_dev') | Out-Null
        Write-Host 'created database content_dev'
    }
}
finally {
    [Runtime.InteropServices.Marshal]::ZeroFreeBSTR($bstr)
    Remove-Item Env:PGPASSWORD -ErrorAction SilentlyContinue
}

$env:PGPASSWORD = 'content_dev'
try {
    Invoke-Psql content_dev content_dev @('-f', (Join-Path $PSScriptRoot 'schema.sql')) | Out-Null
    Write-Host 'schema applied'
    Invoke-Psql content_dev content_dev @('-c', "SELECT string_agg(tablename, ', ') FROM pg_tables WHERE schemaname = 'public'")
}
finally {
    Remove-Item Env:PGPASSWORD -ErrorAction SilentlyContinue
}
