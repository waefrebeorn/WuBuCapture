Add-Type -AssemblyName System.Drawing
Add-Type @"
using System;using System.Runtime.InteropServices;
public class B {
  [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr dc, uint f);
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out R r);
  [DllImport("user32.dll")] public static extern bool SetWindowPos(IntPtr h, IntPtr a, int x,int y,int w,int hh,uint f);
  public struct R { public int L,T,Rr,B; }
}
"@
$p = Get-Process WuBuCapture -ErrorAction Stop
$h = $p.MainWindowHandle
[ B ]::SetWindowPos($h, [IntPtr](-1), 0,0,0,0, 0x0003) | Out-Null   # TOPMOST so the surface is live
Start-Sleep -Milliseconds 400
$r = New-Object B+R
[B]::GetWindowRect($h, [ref]$r) | Out-Null
$w = $r.Rr - $r.L; $hh = $r.B - $r.T
$bmp = New-Object System.Drawing.Bitmap $w, $hh
$g = [System.Drawing.Graphics]::FromImage($bmp)
$out = @()
for ($i=0; $i -lt 45; $i++) {
  $g.Clear([System.Drawing.Color]::Black)
  $hdc = $g.GetHdc()
  [B]::PrintWindow($h, $hdc, 2) | Out-Null
  $g.ReleaseHdc($hdc)
  $sum = 0.0; $n = 0; $mx = 0
  for ($y=0; $y -lt $hh; $y+=13) { for ($x=0; $x -lt $w; $x+=13) {
      $c = $bmp.GetPixel($x,$y); $l = ($c.R+$c.G+$c.B)/3.0; $sum += $l; $n++; if ($l -gt $mx) { $mx = $l } } }
  $out += "{0},{1:F1},{2}" -f $i, ($sum/$n), $mx
  Start-Sleep -Milliseconds 45
}
$out | Set-Content D:\WuBu\WuBuCapture\build\runs\black_probe.csv
"rows=$($out.Count) dark=$(($out | Where-Object { [double]($_ -split ',')[1] -lt 5 }).Count)"
