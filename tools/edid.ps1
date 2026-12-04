# Read and decode the EDID of every attached monitor: manufacturer, product
# code, model name string, and the range limits / CEA block presence.
$root = 'HKLM:\SYSTEM\CurrentControlSet\Enum\DISPLAY'
Get-ChildItem $root | ForEach-Object {
  $mfgKey = $_.PSChildName
  Get-ChildItem $_.PSPath -ErrorAction SilentlyContinue | ForEach-Object {
    $p = Join-Path $_.PSPath 'Device Parameters'
    $edid = (Get-ItemProperty -Path $p -Name EDID -ErrorAction SilentlyContinue).EDID
    if ($null -eq $edid) { return }
    $b = [byte[]]$edid
    if ($b.Length -lt 128) { return }
    # EDID header
    $hdr = ($b[0..7] | ForEach-Object { $_.ToString('X2') }) -join ' '
    if ($hdr -ne '00 FF FF FF FF FF FF 00') { return }
    $m = [char](64 + (($b[8] -shr 2) -band 0x1F)) + [char](64 + ((($b[8] -band 3) -shl 3) -bor (($b[9] -shr 5) -band 7))) + [char](64 + ($b[9] -band 0x1F))
    $prod = '{0:X4}' -f ($b[11] -shl 8 -bor $b[10])
    $name = ''
    $ranges = ''
    for ($i = 54; $i -lt [Math]::Min($b.Length, 126); $i += 18) {
      if ($b[$i] -eq 0 -and $b[$i+1] -eq 0 -and $b[$i+3] -eq 0xFC) {
        $name = -join ($b[($i+5)..($i+17)] | Where-Object { $_ -ge 32 -and $_ -lt 127 } | ForEach-Object { [char]$_ })
      }
      if ($b[$i] -eq 0 -and $b[$i+1] -eq 0 -and $b[$i+3] -eq 0xFD) {
        $ranges = "vrate $($b[$i+5])-$($b[$i+6]) Hz, hrate $($b[$i+7])-$($b[$i+8]) kHz"
      }
    }
    # CEA-861 extension block => may carry HDMI Forum / VRR data
    $ext = if ($b.Length -ge 256) { "ext=1 (CEA/HDMI data present, bytes $($b.Length))" } else { "ext=none ($($b.Length) bytes)" }
    "{0,-10} {1} {2} '{3}'  {4}  {5}" -f $mfgKey, $m, $prod, $name.Trim(), $ranges, $ext
  }
}
