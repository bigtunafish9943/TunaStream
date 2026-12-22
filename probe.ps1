$ErrorActionPreference='Continue'
Set-Service Audiosrv -StartupType Manual -ErrorAction SilentlyContinue
Start-Service AudioEndpointBuilder -ErrorAction SilentlyContinue; Start-Service Audiosrv
Get-Service Audiosrv,AudioEndpointBuilder | Format-Table -Auto | Out-String
"Windows build: $([Environment]::OSVersion.Version)"
Add-Type -TypeDefinition @'
using System; using System.Runtime.InteropServices;
public static class P {
  [DllImport("combase.dll")] static extern int RoGetActivationFactory(IntPtr n, ref Guid iid, out IntPtr f);
  [DllImport("combase.dll", CharSet=CharSet.Unicode)] static extern int WindowsCreateString(string s, int n, out IntPtr h);
  [DllImport("combase.dll")] static extern IntPtr WindowsGetStringRawBuffer(IntPtr h, out int n);
  [DllImport("kernel32.dll", SetLastError=true)] public static extern IntPtr OpenProcess(uint a, bool i, uint pid);
  [DllImport("kernel32.dll")] public static extern bool CloseHandle(IntPtr h);
  [UnmanagedFunctionPointer(CallingConvention.StdCall)] delegate int SetD(IntPtr t, uint pid, int flow, int role, IntPtr dev);
  [UnmanagedFunctionPointer(CallingConvention.StdCall)] delegate int GetD(IntPtr t, uint pid, int flow, int role, out IntPtr dev);
  static IntPtr f;
  public static string Init(){ IntPtr n; string c="Windows.Media.Internal.AudioPolicyConfig"; WindowsCreateString(c,c.Length,out n);
    string r=""; foreach(var g in new[]{"ab3d4648-e242-459f-b02f-541c70306324","2a59116d-6c4f-45e0-a74f-707e3fef9258"}){ var id=new Guid(g); int hr=RoGetActivationFactory(n,ref id,out f); r+=g+" hr=0x"+hr.ToString("x8")+"; "; if(hr>=0&&f!=IntPtr.Zero) break; } return r; }
  static T M<T>(int i){ return (T)(object)Marshal.GetDelegateForFunctionPointer(Marshal.ReadIntPtr(Marshal.ReadIntPtr(f), i*IntPtr.Size), typeof(T)); }
  public static string Set(uint pid,string dev){ IntPtr h=IntPtr.Zero; if(dev!="") WindowsCreateString(dev,dev.Length,out h); string r=""; for(int role=0;role<2;role++) r+="0x"+M<SetD>(25)(f,pid,0,role,h).ToString("x8")+" "; return r; }
  public static string Get(uint pid){ string r=""; for(int role=0;role<2;role++){ IntPtr h; int hr=M<GetD>(26)(f,pid,0,role,out h); int n; string s=(hr>=0&&h!=IntPtr.Zero)?Marshal.PtrToStringUni(WindowsGetStringRawBuffer(h,out n)):""; r+="0x"+hr.ToString("x8")+" ["+s+"] "; } return r; }
}
'@
"factory: " + [P]::Init()
$dev='\\?\SWD#MMDEVAPI#{0.0.0.00000000}.{29dd7668-45b2-4846-882d-950f55bf7eb8}#{e6327cad-dcec-4949-ae8a-991e976a79d2}'
Copy-Item C:\Windows\System32\PING.EXE "$env:TEMP\probegame.exe"
function Game { Start-Process "$env:TEMP\probegame.exe" -ArgumentList '-t 127.0.0.1' -PassThru -WindowStyle Hidden }
$g=Game; Start-Sleep 2
"1 fresh:                 " + [P]::Get($g.Id)
"2 set:                   " + [P]::Set($g.Id,$dev)
"3 after set:             " + [P]::Get($g.Id)
$h=[P]::OpenProcess(0x101000,$false,$g.Id)
Stop-Process -Id $g.Id -Force; Start-Sleep 2
"4 get, closed, held:     " + [P]::Get($g.Id)
"5 clear, closed, held:   " + [P]::Set($g.Id,'')
$old=$g.Id; $g2=Game; Start-Sleep 2
"6 next run after 5:      " + [P]::Get($g2.Id)
"7 set again:             " + [P]::Set($g2.Id,$dev) + [P]::Get($g2.Id)
[void][P]::CloseHandle($h); $id2=$g2.Id; Stop-Process -Id $id2 -Force; $g.Dispose(); $g2.Dispose(); [GC]::Collect(); Start-Sleep 3
"8 clear, closed for good:" + [P]::Set($id2,'')
$g3=Game; Start-Sleep 1
"9 next run after 8:      " + [P]::Get($g3.Id)
"10 clear while running:  " + [P]::Set($g3.Id,'') + [P]::Get($g3.Id)
Stop-Process -Id $g3.Id -Force; Start-Sleep 1; $g4=Game; Start-Sleep 1
"11 next run after 10:    " + [P]::Get($g4.Id)
Stop-Process -Id $g4.Id -Force
