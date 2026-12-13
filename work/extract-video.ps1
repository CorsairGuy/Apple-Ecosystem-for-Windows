Add-Type -AssemblyName PresentationCore, PresentationFramework, WindowsBase
$ErrorActionPreference = 'Stop'
$script:opened = $false
$path = 'C:\Users\admin\Documents\Bandicam\bandicam 2026-12-05 11-22-44-990.mp4'
$player = [System.Windows.Media.MediaPlayer]::new()
$player.add_MediaOpened({ $script:opened = $true })
$player.Open([Uri]::new($path))
$frame = [System.Windows.Threading.DispatcherFrame]::new()
$timer = [System.Windows.Threading.DispatcherTimer]::new()
$timer.Interval = [TimeSpan]::FromMilliseconds(10)
$timer.add_Tick({
  if ($script:opened) { $timer.Stop(); $frame.Continue = $false }
})
$timer.Start()
[System.Windows.Threading.Dispatcher]::PushFrame($frame)
if (-not $script:opened) { throw 'Media open timeout' }
$w = [int]$player.NaturalVideoWidth
$h = [int]$player.NaturalVideoHeight
Write-Output ("Video dimensions " + $w + "x" + $h + "; duration " + $player.NaturalDuration.TimeSpan)
$player.Position = [TimeSpan]::FromSeconds(1)
$player.Play()
$frame2 = [System.Windows.Threading.DispatcherFrame]::new()
$timer2 = [System.Windows.Threading.DispatcherTimer]::new()
$timer2.Interval = [TimeSpan]::FromMilliseconds(10)
$clock = [Diagnostics.Stopwatch]::StartNew()
$timer2.add_Tick({
  if ($clock.ElapsedMilliseconds -ge 400) { $timer2.Stop(); $frame2.Continue = $false }
})
$timer2.Start()
[System.Windows.Threading.Dispatcher]::PushFrame($frame2)
$player.Pause()
$visual = [System.Windows.Media.DrawingVisual]::new()
$drawing = [System.Windows.Media.VideoDrawing]::new()
$drawing.Player = $player
$drawing.Rect = [System.Windows.Rect]::new(0,0,$w,$h)
$ctx = $visual.RenderOpen()
$ctx.DrawDrawing($drawing)
$ctx.Close()
$bmp = [System.Windows.Media.Imaging.RenderTargetBitmap]::new($w,$h,96,96,[System.Windows.Media.PixelFormats]::Pbgra32)
$bmp.Render($visual)
$encoder = [System.Windows.Media.Imaging.PngBitmapEncoder]::new()
$encoder.Frames.Add([System.Windows.Media.Imaging.BitmapFrame]::Create($bmp))
$out = 'C:\Users\admin\Documents\Codex\2026-11-23\c-users-admin-documents-codex-2026\ecosystem-publish\work\video-reference\source-frame.png'
$fs = [System.IO.File]::Open($out,[System.IO.FileMode]::Create)
$encoder.Save($fs)
$fs.Dispose()
$player.Close()
Write-Output ("Wrote " + $out)
