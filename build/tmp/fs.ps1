Add-Type -AssemblyName System.Windows.Forms
Add-Type @"
using System;using System.Runtime.InteropServices;
public class K {
  [DllImport("user32.dll")] public static extern IntPtr SendMessage(IntPtr h, uint m, IntPtr w, IntPtr l);
  [DllImport("user32.dll")] public static extern bool GetCursorPos(out P p);
  [DllImport("user32.dll")] public static extern bool SetCursorPos(int x,int y);
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out R r);
  public struct P { public int X,Y; }
  public struct R { public int L,T,Rr,B; }
}
"@
$p = Get-Process WuBuCapture
$c = New-Object K+P; [K]::GetCursorPos([ref]$c) | Out-Null
$r0 = New-Object K+R; [K]::GetWindowRect($p.MainWindowHandle, [ref]$r0) | Out-Null
"before: $($r0.Rr-$r0.L)x$($r0.B-$r0.T)"
[K]::SetCursorPos(1700, 700) | Out-Null    # primary monitor centre
Start-Sleep -Milliseconds 200
[K]::SendMessage($p.MainWindowHandle, 0x0100, [IntPtr]0x46, [IntPtr]1) | Out-Null
Start-Sleep -Milliseconds 1500
$alive = Get-Process WuBuCapture -ErrorAction SilentlyContinue
if ($alive) {
  $r = New-Object K+R; [K]::GetWindowRect($alive.MainWindowHandle, [ref]$r) | Out-Null
  "after : $($r.Rr-$r.L)x$($r.B-$r.T) at $($r.L),$($r.T)"
} else { "PROCESS DIED on F" }
[K]::SetCursorPos($c.X, $c.Y) | Out-Null
