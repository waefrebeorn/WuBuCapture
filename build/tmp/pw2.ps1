Add-Type -AssemblyName System.Drawing
Add-Type @"
using System;using System.Runtime.InteropServices;
public class W {
  [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr hdc, uint f);
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out R r);
  [DllImport("user32.dll")] public static extern bool SetWindowPos(IntPtr h, IntPtr a, int x,int y,int w,int hh,uint f);
  [DllImport("user32.dll")] public static extern bool ShowWindow(IntPtr h, int c);
  public struct R { public int L,T,Rr,B; }
}
"@
$p = Get-Process WuBuCapture
$h = $p.MainWindowHandle
[W]::ShowWindow($h, 9) | Out-Null        # SW_RESTORE
[W]::SetWindowPos($h, [IntPtr](-1), 0,0,0,0, 0x0003 -bor 0x0040) | Out-Null  # TOPMOST + SHOWWINDOW
Start-Sleep -Milliseconds 500
$r = New-Object W+R
[W]::GetWindowRect($h, [ref]$r) | Out-Null
$w = $r.Rr - $r.L; $hh = $r.B - $r.T
$bmp = New-Object System.Drawing.Bitmap $w, $hh
$g = [System.Drawing.Graphics]::FromImage($bmp)
$hdc = $g.GetHdc()
$ok = [W]::PrintWindow($h, $hdc, 2)     # PW_RENDERFULLCONTENT
$g.ReleaseHdc($hdc)
$bmp.Save("D:\WuBu\WuBuCapture\build\runs\pw2.png", [System.Drawing.Imaging.ImageFormat]::Png)
"PrintWindow(flag=2) -> $ok  ${w}x${hh}"
