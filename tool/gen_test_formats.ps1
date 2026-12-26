$ErrorActionPreference = "Continue"
$outDir = "test_audio_formats"
if (!(Test-Path $outDir)) { New-Item -ItemType Directory -Path $outDir | Out-Null }

$base = @(
    "-hide_banner", "-loglevel", "error",
    "-f", "lavfi", "-i", "anullsrc=r=44100:cl=mono",
    "-t", "0.5"
)

$jobs = @(
    @{ ext="mp3";  args=@("-c:a","libmp3lame","-b:a","128k") },
    @{ ext="mp2";  args=@("-c:a","mp2","-b:a","128k") },
    @{ ext="flac"; args=@("-c:a","flac") },
    @{ ext="m4a";  args=@("-c:a","aac","-b:a","128k") },
    @{ ext="mp4";  args=@("-c:a","aac","-b:a","128k","-movflags","+faststart") },
    @{ ext="aac";  args=@("-c:a","aac","-b:a","128k","-f","adts") },
    @{ ext="ogg";  args=@("-c:a","libvorbis") },
    @{ ext="oga";  args=@("-c:a","libvorbis") },
    @{ ext="opus"; args=@("-c:a","libopus","-b:a","128k") },
    @{ ext="spx";  args=@("-c:a","libspeex") },
    @{ ext="wav";  args=@() },
    @{ ext="aiff"; args=@("-c:a","pcm_s16be") },
    @{ ext="aif";  args=@("-c:a","pcm_s16be") },
    @{ ext="wma";  args=@("-c:a","wmav2","-b:a","128k") },
    @{ ext="asf";  args=@("-c:a","wmav2","-b:a","128k","-f","asf") },
    @{ ext="wv";   args=@("-c:a","wavpack") }
)

$ok = @(); $fail = @()

foreach ($j in $jobs) {
    $file = Join-Path $outDir ("test." + $j.ext)
    $cmd = @("ffmpeg") + $base + $j.args + @("-y", $file)
    & $cmd[0] @($cmd[1..($cmd.Count-1)]) 2>&1 | Out-Null

    if ($LASTEXITCODE -eq 0 -and (Test-Path $file) -and (Get-Item $file).Length -gt 0) {
        $ok += $j.ext
        Write-Host ("[OK]   test." + $j.ext) -ForegroundColor Green
    } else {
        $fail += $j.ext
        Write-Host ("[FAIL] test." + $j.ext + "  (编码器或封装器可能未启用)") -ForegroundColor Yellow
    }
}

Write-Host ""
Write-Host "生成完成。"
Write-Host ("成功: " + ($ok -join ", "))
if ($fail.Count -gt 0) {
    Write-Host ("失败: " + ($fail -join ", ")) -ForegroundColor Yellow
    Write-Host "失败的格式说明你的 FFmpeg 构建中没有对应的编码器/封装器。"
}

Write-Host ""
Write-Host "现在用 ffprobe 快速验证每个文件是否能被正常解析："
Get-ChildItem $outDir -File | ForEach-Object {
    $name = $_.Name
    $info = & ffprobe -v error -show_entries format=format_name,duration -of csv=p=0 $_.FullName 2>&1
    if ($LASTEXITCODE -eq 0) {
        Write-Host ("[OK]   " + $name + "  ->  " + $info.Trim()) -ForegroundColor Green
    } else {
        Write-Host ("[FAIL] " + $name) -ForegroundColor Red
    }
}