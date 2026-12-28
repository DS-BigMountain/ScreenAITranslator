[CmdletBinding()]
param([string]$BuildRoot = (Join-Path (Split-Path -Parent $PSScriptRoot) 'build'))
$ErrorActionPreference = 'Stop'
$cache = Join-Path $BuildRoot '_deps/ocr'
$runtime = Join-Path $BuildRoot 'ocr-runtime'
New-Item -ItemType Directory -Force -Path $cache, "$runtime/models", "$runtime/licenses" | Out-Null
function Get-Verified([string]$Url, [string]$Path, [string]$Hash, [string]$FallbackUrl = '') {
    if (!(Test-Path -LiteralPath $Path) -or (Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash -ne $Hash) {
        $urls = @($Url)
        if ($FallbackUrl) { $urls += $FallbackUrl }
        $downloaded = $false
        $lastError = $null
        foreach ($candidate in $urls) {
            try {
                Invoke-WebRequest -Uri $candidate -OutFile "$Path.download" -UseBasicParsing
                $downloaded = $true
                break
            } catch {
                $lastError = $_
                Remove-Item -LiteralPath "$Path.download" -Force -ErrorAction SilentlyContinue
            }
        }
        if (!$downloaded) { throw $lastError }
        if ((Get-FileHash -LiteralPath "$Path.download" -Algorithm SHA256).Hash -ne $Hash) {
            Remove-Item -LiteralPath "$Path.download" -Force -ErrorAction SilentlyContinue
            throw "OCR dependency integrity failure: $Path"
        }
        Move-Item -LiteralPath "$Path.download" -Destination $Path -Force
    }
}
Get-Verified 'https://api.nuget.org/v3-flatcontainer/microsoft.ml.onnxruntime/1.22.1/microsoft.ml.onnxruntime.1.22.1.nupkg' "$cache/onnxruntime.nupkg" '7B091E012DCFEF2F9CC965F2252041101B1840C748FFBC1C18BA047BD6508B1C'
Add-Type -AssemblyName System.IO.Compression.FileSystem
if (!(Test-Path -LiteralPath "$cache/ort/build/native/include/onnxruntime_cxx_api.h")) {
    [IO.Compression.ZipFile]::ExtractToDirectory("$cache/onnxruntime.nupkg", "$cache/ort")
}
$base = 'https://www.modelscope.cn/models/RapidAI/RapidOCR/resolve/v3.10.0/onnx/PP-OCRv5'
Get-Verified "$base/det/ch_PP-OCRv5_det_mobile.onnx" "$runtime/models/det.onnx" '4D97C44A20D30A81AAD087D6A396B08F786C4635742AFC391F6621F5C6AE78AE'
Get-Verified "$base/rec/ch_PP-OCRv5_rec_mobile.onnx" "$runtime/models/rec-ja.onnx" '5825FC7EBF84AE7A412BE049820B4D86D77620F204A041697B0494669B1742C5'
Get-Verified "$base/rec/en_PP-OCRv5_rec_mobile.onnx" "$runtime/models/rec-en.onnx" 'C3461ADD59BB4323ECBA96A492AB75E06DDA42467C9E3D0C18DB5D1D21924BE8'
Get-Verified "$base/rec/korean_PP-OCRv5_rec_mobile.onnx" "$runtime/models/rec-ko.onnx" 'CD6E2EA50F6943CA7271EB8C56A877A5A90720B7047FE9C41A2E541A25773C9B'
Get-Verified "$base/rec/latin_PP-OCRv5_rec_mobile.onnx" "$runtime/models/rec-latin.onnx" 'B20BD37C168A570F583AFBC8CD7925603890EFBCDC000A59E22C269D160B5F5A'
Get-Verified "$base/rec/cyrillic_PP-OCRv5_rec_mobile.onnx" "$runtime/models/rec-ru.onnx" '90F761B4BFCCE0C8C561C0CB5C887B0971D3EC01C32164BDF7374A35B0982711'
Get-Verified "$base/rec/th_PP-OCRv5_rec_mobile.onnx" "$runtime/models/rec-th.onnx" 'DE541DD83161C241FF426F7ECFD602A0BA77D686CF3AB9A6C255EA82FD08006E'
Get-Verified "$base/rec/arabic_PP-OCRv5_rec_mobile.onnx" "$runtime/models/rec-ar.onnx" 'C1192E632D0BAA9146AE5B756A0E635E3DC63C1733737EBFD1629E87144E9295'
Get-Verified "$base/rec/el_PP-OCRv5_rec_mobile.onnx" "$runtime/models/rec-el.onnx" 'B4368BCCD557123C702B7549FEE6CD1E94B581337D1C9B65310F109131542B7F'
Get-Verified "$base/rec/devanagari_PP-OCRv5_rec_mobile.onnx" "$runtime/models/rec-hi.onnx" 'D6F0A906580E3FA6B324A318718F1F31F268B6EA8EF985F91C2012A37F52C91E'
# Strongest-available upgrade set. Each file is optional at runtime: the application
# prefers it when present and falls back to the mobile weights above when staged without it.
# Optional stronger detector. The 88 MB server weights split large headline lines into
# per-word fragments and add roughly 3.2 s per page on CPU, while mobile detection keeps
# byte-identical line boxes for the layout baseline. Placing det-server.onnx in
# models/ enables it without a rebuild. Source and integrity for manual staging:
# https://www.modelscope.cn/models/RapidAI/RapidOCR/resolve/v3.10.0/onnx/PP-OCRv5/det/ch_PP-OCRv5_det_server.onnx
# SHA256 0F8846B1D4BBA223A2A2F9D9B44022FBC22CC019051A602B41A7FDA9667E4CAD
# Japanese/Chinese/English recognizer: PP-OCRv6 small is a unified 50-language model
# (kana and CJK included) that runs close to mobile speed on CPU.
$v6 = 'https://www.modelscope.cn/models/RapidAI/RapidOCR/resolve/master/onnx/PP-OCRv6'
Get-Verified "$v6/rec/PP-OCRv6_rec_small.onnx" "$runtime/models/rec-ja-server.onnx" '6F327246B50388F3C176AE304BD95767EA6DC0C9AE92153EF8CBE210B3C14884'
# Text-line orientation (0/180 degrees): corrects upside-down crops before recognition.
Get-Verified "$base/cls/ch_PP-LCNet_x1_0_textline_ori_cls_server.onnx" "$runtime/models/cls.onnx" '7D3C02EF6C7DA8AE08B4347CC7695B2081AAE68C325D64375724ECF39C99E743'
$mangaRev = 'd65838996a00ef6b1c73ca3a700d7a8c5fbbef8a'
$mangaBase = "https://huggingface.co/Kellenok/PP-OCRv6_manga/resolve/$mangaRev"
$mangaMirror = "https://hf-mirror.com/Kellenok/PP-OCRv6_manga/resolve/$mangaRev"
Get-Verified "$mangaBase/det/manga_det.onnx" "$runtime/models/manga_det.onnx" '97C434AE8DEAAD83513FB132B605D5085A3AF8FFAC2CB15E2AA096815C206172' "$mangaMirror/det/manga_det.onnx"
Get-Verified "$mangaBase/rec/manga_rec.onnx" "$runtime/models/manga_rec.onnx" '5288BD221A9A047C6B7D1FF56BB98DE8C875FB613DF98EBE8754946448BDA540' "$mangaMirror/rec/manga_rec.onnx"
Get-Verified "$mangaBase/ppocrv6_dict.txt" "$runtime/models/ppocrv6_dict.txt" '4F0F8971ECB95E3A4D278985D6EAAC154413E81FDA0B4C941DB17389580E9E9B' "$mangaMirror/ppocrv6_dict.txt"
Copy-Item -LiteralPath "$cache/ort/runtimes/win-x64/native/onnxruntime.dll" -Destination $runtime -Force
Copy-Item -LiteralPath "$cache/ort/LICENSE" -Destination "$runtime/licenses/ONNXRuntime-LICENSE.txt" -Force
Copy-Item -LiteralPath "$cache/ort/ThirdPartyNotices.txt" -Destination "$runtime/licenses/ONNXRuntime-ThirdPartyNotices.txt" -Force
Copy-Item -LiteralPath "$PSScriptRoot/../third_party/ocr/PaddleOCR-LICENSE.txt", "$PSScriptRoot/../third_party/ocr/RapidOCR-LICENSE.txt", "$PSScriptRoot/../third_party/ocr/NOTICE.txt" -Destination "$runtime/licenses" -Force
$signature = Get-AuthenticodeSignature -LiteralPath "$runtime/onnxruntime.dll"
if ($signature.Status -ne 'Valid') { throw "ONNX Runtime signature verification failed: $($signature.Status)" }
Write-Host 'OCR models verified; ONNX Runtime signature valid.'

