# Generates a 30s, 48 kHz, mono, 16-bit sine WAV at scripts/tone.wav (a reliable,
# continuous audio source for headless capture tests).
$ErrorActionPreference = "Stop"
$sr = 48000
$dur = 30
$freq = 440.0
$n = $sr * $dur
$data = New-Object byte[] ($n * 2)
for ($i = 0; $i -lt $n; $i++) {
  $v = [int]([Math]::Sin(2.0 * [Math]::PI * $freq * $i / $sr) * 12000)
  $b = [BitConverter]::GetBytes([int16]$v)
  $data[$i * 2] = $b[0]
  $data[$i * 2 + 1] = $b[1]
}
$h = New-Object byte[] 44
[BitConverter]::GetBytes([uint32]0x46464952).CopyTo($h, 0)              # "RIFF"
[BitConverter]::GetBytes([uint32](36 + $n * 2)).CopyTo($h, 4)
$h[8] = 0x57; $h[9] = 0x41; $h[10] = 0x56; $h[11] = 0x45              # "WAVE"
$h[12] = 0x66; $h[13] = 0x6D; $h[14] = 0x74; $h[15] = 0x20            # "fmt "
[BitConverter]::GetBytes([uint32]16).CopyTo($h, 16)
[BitConverter]::GetBytes([uint16]1).CopyTo($h, 20)                    # PCM
[BitConverter]::GetBytes([uint16]1).CopyTo($h, 22)                    # mono
[BitConverter]::GetBytes([uint32]$sr).CopyTo($h, 24)
[BitConverter]::GetBytes([uint32]($sr * 2)).CopyTo($h, 28)            # byte rate
[BitConverter]::GetBytes([uint16]2).CopyTo($h, 32)                    # block align
[BitConverter]::GetBytes([uint16]16).CopyTo($h, 34)                   # bits
$h[36] = 0x64; $h[37] = 0x61; $h[38] = 0x74; $h[39] = 0x61            # "data"
[BitConverter]::GetBytes([uint32]($n * 2)).CopyTo($h, 40)
$out = "$PSScriptRoot\tone.wav"
$ms = New-Object IO.MemoryStream
$ms.Write($h, 0, 44)
$ms.Write($data, 0, $data.Length)
[IO.File]::WriteAllBytes($out, $ms.ToArray())
Write-Output "wrote $out ($($n * 2 + 44) bytes)"
