Add-Type -AssemblyName System.Drawing
Add-Type -AssemblyName System.Windows.Forms
$p = Get-Process WuBuCapture
$sig = '[DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);'
$t = Add-Type -MemberDefinition $sig -Name Fg -PassThru
$t::SetForegroundWindow($p.MainWindowHandle) | Out-Null
Start-Sleep -Milliseconds 350
$r = [System.Windows.Forms.Screen]::PrimaryScreen.Bounds
$bmp = New-Object System.Drawing.Bitmap $r.Width, $r.Height
$g = [System.Drawing.Graphics]::FromImage($bmp)
$g.CopyFromScreen($r.X, $r.Y, 0, 0, $bmp.Size)
$bmp.Save("D:\WuBu\WuBuCapture\build\runs\screen.png", [System.Drawing.Imaging.ImageFormat]::Png)
"screen.png $($r.Width)x$($r.Height)"
