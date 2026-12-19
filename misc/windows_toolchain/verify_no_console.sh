#!/usr/bin/env bash
# `culebra build --no-console --icon`, on Windows: the executable carries the
# icon, a shell still reads its output and its exit status, and started apart
# from any shell (as a double click starts it) it holds no console, where the
# same program built without the flag holds one.
#
# Usage: misc/windows_toolchain/verify_no_console.sh <culebra.exe> [work dir]
set -euo pipefail

exe=${1:?usage: verify_no_console.sh <culebra.exe> [work dir]}
[ "${exe#/}" = "$exe" ] && exe="$PWD/$exe"
work=${2:-$(mktemp -d)}
cd "$work"
fail() {
  echo "${GITHUB_ACTIONS:+::error::}verify_no_console: $*" >&2
  exit 1
}

cat > app.cul <<'EOF'
# the icon: one 16 x 16 PNG
let side = 16
let art = Canvas.Sprite.blank(side, side, Canvas.rgba(200, 80, 40)).to_png()
if Sys.argv.size() > 0 && Sys.argv[0] == "icon" {
  let head = String.pack("u16", [0, 1, 1]) + String.pack("u8", [side, side, 0, 0])
  FS.write("app.ico", head + String.pack("u16", [1, 32]) + String.pack("u32", [art.size(), 22]) + art)
} else if Sys.argv.size() > 0 && Sys.argv[0] == "wait" {
  # a print with nowhere to go is dropped, and the program goes on
  println("out")
  IO.eprintln("err")
  FS.write(Sys.argv[1], "up")
  Time.sleep(20.0)
} else {
  println("out")
  IO.eprintln("err")
  Sys.exit(3)
}
EOF
"$exe" --vm app.cul icon
"$exe" build app.cul -o plain.exe
"$exe" build app.cul -o app.exe --no-console --icon app.ico

rc=0
./app.exe >out.txt 2>err.txt || rc=$?
said="$(tr -d '\r' < out.txt) $(tr -d '\r' < err.txt) $rc"
[ "$said" = "out err 3" ] || fail "from a shell: [$said]"

cat > probe.ps1 <<'EOF'
param([string]$Exe, [string]$Mark, [int]$DropType, [int]$DropName, [int]$DropLang)
$ErrorActionPreference = 'Stop'
Add-Type -Namespace W -Name K -MemberDefinition @'
[DllImport("kernel32.dll", SetLastError = true)] public static extern bool FreeConsole();
[DllImport("kernel32.dll", SetLastError = true)] public static extern bool AttachConsole(uint pid);
[DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)] public static extern IntPtr BeginUpdateResourceW(string file, bool clear);
[DllImport("kernel32.dll", SetLastError = true)] public static extern bool UpdateResourceW(IntPtr update, IntPtr type, IntPtr name, ushort lang, IntPtr data, uint size);
[DllImport("kernel32.dll", SetLastError = true)] public static extern bool EndUpdateResourceW(IntPtr update, bool discard);
[DllImport("shell32.dll", CharSet = CharSet.Unicode)] public static extern uint ExtractIconExW(string file, int index, IntPtr large, IntPtr small, uint n);
'@
if ($DropType) {
  $u = [W.K]::BeginUpdateResourceW($Exe, $false)
  if (-not [W.K]::UpdateResourceW($u, [IntPtr]$DropType, [IntPtr]$DropName, $DropLang, [IntPtr]::Zero, 0)) { throw "no resource $DropType/$DropName in $Exe" }
  if (-not [W.K]::EndUpdateResourceW($u, $false)) { throw "cannot rewrite $Exe" }
}
$icons = [W.K]::ExtractIconExW($Exe, -1, [IntPtr]::Zero, [IntPtr]::Zero, 0)
# through the shell, as Explorer starts it: a console of its own or none
$p = Start-Process -FilePath $Exe -ArgumentList 'wait', $Mark -PassThru
for ($i = 0; $i -lt 100 -and -not (Test-Path $Mark); $i++) { Start-Sleep -Milliseconds 100 }
$up = (Test-Path $Mark) -and -not $p.HasExited
# a console can be attached to only while the process holds one
[void][W.K]::FreeConsole()
$console = [W.K]::AttachConsole([uint32]$p.Id)
if (-not $p.HasExited) { $p.Kill() }
Set-Content -Path "$Mark.result" -Value "up=$up console=$console icons=$icons"
EOF
probe() {  # <exe> <mark> [type name language of a resource to drop first]
  powershell.exe -NoProfile -ExecutionPolicy Bypass -File "$(cygpath -w "$PWD/probe.ps1")" \
    "$(cygpath -w "$PWD/$1")" "$(cygpath -w "$PWD/$2")" "${@:3}" >&2 || true
  tr -d '\r' < "$2.result"  # up=... console=... icons=...
}
plain=$(probe plain.exe plain.mark)
app=$(probe app.exe app.mark)
# each of the two ways alone, as either covers for the other: without the
# manifest (24/1, US English) the program leaves its console itself; without
# the marker (10/192) only Windows 11 24H2 on (build 26100) makes none
cp app.exe leaves.exe
cp app.exe asks.exe
leaves=$(probe leaves.exe leaves.mark 24 1 1033)
asks=$(probe asks.exe asks.mark 10 192 0)
build=$(powershell.exe -NoProfile -Command '[Environment]::OSVersion.Version.Build' | tr -d '\r')
makes=True
[ "$build" -lt 26100 ] || makes=False
echo "Windows build $build"
echo "plain:  $plain"
echo "app:    $app"
echo "leaves: $leaves"
echo "asks:   $asks"
[ "$plain" = "up=True console=True icons=0" ] || fail "the program without the flag: $plain"
[ "$app" = "up=True console=False icons=1" ] || fail "the program with it: $app"
[ "$leaves" = "up=True console=False icons=1" ] || fail "without the manifest: $leaves"
[ "$asks" = "up=True console=$makes icons=1" ] || fail "with the manifest alone: $asks"
echo "OK: no console of its own, output and status kept from a shell, the icon in it"
