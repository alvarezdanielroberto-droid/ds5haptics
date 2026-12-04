# deepfilter.ps1 — Compila DeepFilterNet (separación de voces con IA, MIT/Apache-2.0) como
# librería para ds5haptics y la copia, con su modelo, a la carpeta del zip.
# Lo usa la compilación automática de GitHub. Si algo falla, avisa y el zip sale sin la
# librería: ds5haptics funciona igual, solo que sin la opción voces_ia.
#
# deepfilter.ps1 — Builds DeepFilterNet (AI voice separation, MIT/Apache-2.0) as a library for
# ds5haptics and copies it, with its model, into the zip folder. If anything fails, it warns and
# the zip ships without it (ds5haptics works the same, just without voces_ia).
param([Parameter(Mandatory = $true)][string]$Dest)
$Dest = (Resolve-Path $Dest).Path   # ruta completa: más abajo se cambia de carpeta

$tag = 'v0.5.6'
try {
    if (-not (Test-Path dfn)) {
        git clone --depth 1 --branch $tag https://github.com/Rikorose/DeepFilterNet.git dfn
        if ($LASTEXITCODE -ne 0) {
            Write-Warning "No existe la versión $tag; uso la rama principal"
            git clone --depth 1 https://github.com/Rikorose/DeepFilterNet.git dfn
            if ($LASTEXITCODE -ne 0) { throw 'git clone falló' }
        }
    }
    Push-Location dfn
    try {
        # 'cargo rustc --crate-type cdylib': la versión publicada solo arma la librería de Rust
        # (libdf.rlib); así sale también df.dll, la que puede cargar ds5haptics.
        # La versión publicada fija dependencias viejas: 'time' anterior a 0.3.35 ya no compila
        # con el Rust actual (error E0282). Se actualiza esa; si igual falla, se actualiza todo.
        cargo update -p time
        cargo rustc --release -p deep_filter --features capi --crate-type cdylib
        if ($LASTEXITCODE -ne 0) {
            Write-Warning 'Falló la compilación; pruebo con todas las dependencias actualizadas'
            cargo update
            cargo rustc --release -p deep_filter --features capi --crate-type cdylib
            if ($LASTEXITCODE -ne 0) { throw 'cargo build falló' }
        }
        $dll = Get-ChildItem target/release -Filter *.dll | Where-Object { $_.Name -match '^(df|deep_filter|deepfilter)\.dll$' } | Select-Object -First 1
        if (-not $dll) {
            Get-ChildItem target/release | Format-Table Name, Length
            throw 'no encontré la DLL de DeepFilterNet'
        }
        # ¿Exporta las funciones que usa ds5haptics?
        $bytes = [System.Text.Encoding]::ASCII.GetString([System.IO.File]::ReadAllBytes($dll.FullName))
        foreach ($fn in 'df_create', 'df_get_frame_length', 'df_process_frame', 'df_free', 'df_set_atten_lim') {
            Write-Host ("  {0}: {1}" -f $fn, $(if ($bytes.Contains($fn)) { 'sí' } else { 'NO' }))
        }
        $model = Get-ChildItem models -Filter 'DeepFilterNet3_onnx.tar.gz' | Select-Object -First 1
        if (-not $model) { throw 'no encontré models/DeepFilterNet3_onnx.tar.gz' }
        if ($model.Length -lt 100KB) { throw "el modelo pesa $($model.Length) bytes (¿falta Git LFS?)" }
        Copy-Item $dll.FullName (Join-Path $Dest 'deepfilter.dll')
        Copy-Item $model.FullName (Join-Path $Dest 'DeepFilterNet3_onnx.tar.gz')
        if (Test-Path LICENSE-MIT) { Copy-Item LICENSE-MIT (Join-Path $Dest 'DeepFilterNet-LICENSE-MIT.txt') }
        Write-Host "DeepFilterNet: $($dll.Name) ($([math]::Round($dll.Length / 1MB, 1)) MB) y modelo copiados."
    } finally {
        Pop-Location
    }
} catch {
    Write-Warning "DeepFilterNet no se pudo compilar: $_. El zip sale sin voces_ia."
}
# Que un error de cargo/git no haga fallar el paso del zip (GitHub mira el último código de salida)
$global:LASTEXITCODE = 0
