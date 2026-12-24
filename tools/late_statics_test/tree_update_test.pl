# tree_update_test.pl <source tree> <SkyrimSE.exe 1.5.97>: the engine patch of Trees Update on Long Frames against the game's own file (read only): the
# pattern is where the source says, only there, and with the patch the update has its time on every frame. Without the patch in the tree: what the game does.
use strict; use warnings; my ($t, $exe) = @ARGV; my $bad = 0;
sub check { my ($ok, $what) = @_; printf "%s  %s\n", $ok ? "ok  " : "FAIL", $what; $bad++ unless $ok }
open my $f, "<:raw", $exe or die; my $text; seek $f, 0x400, 0; read $f, $text, 0x1507A00; my $rva = 0x1000;
sub at { my ($a, $n) = @_; substr $text, $a - $rva, $n } sub data { my $a = shift; seek $f, $a < 0x1DB0000 ? $a - 0x1509000 + 0x1507E00 : $a - 0x1DB0000 + 0x1DAE400, 0; read $f, my $b, 4; unpack "f", $b }
my $src = do { local $/; open my $g, "<:raw", "$t/src/EngineFixes/UpstreamEngineFixes.cpp" or die; my $s = <$g>; $s =~ s{\r\n}{\n}g; $s };
my $fn = 0x3DDC30;  # ID 26497
check(unpack("l<", at(0x5B32AB + 1, 4)) + 0x5B32AB + 5 == $fn && at(0x5B32AB, 1) eq "\xE8", "Main::Update calls the tree update at +0x2BB");
check(at(0x5B2FF0 + 0x5D2, 1) eq "\xE8" && 0x2BB < 0x5D2, "... before it draws the frame (+0x5D2)");
check(at($fn, 9) eq "\x45\x84\xC0\x0F\x85\xFB\x00\x00\x00", "... and not while the game is paused (its third argument ends it at once)");
my ($limit, $most) = map { data($_) } 0x16028A0, 0x1DEA3D8;
check($limit == 35 && abs($most - 1.5) < 1e-6, "the limits in the file: $limit ms and $most ms");
my ($pattern) = $src =~ /InstallTreeUpdate\(\).*?budget =\s*"([^"]+)"/s; my ($off, $sub) = $src =~ /budgetOffset = (0x\w+), subtractionOffset = (0x\w+)/; my $patched = 0;
if ($pattern) {
	my $re = join "", map { $_ eq "??" ? "." : sprintf "\\x%s", $_ } split / /, $pattern;
	check(!!scalar(at($fn + hex $off, 64) =~ /^$re/s), "the source's pattern fits at +$off"); my $n = () = $text =~ /$re/sg; check($n == 1, "... and nowhere else ($n)");
	check(at($fn + hex($off) + hex($sub), 4) eq "\xF3\x0F\x5C\xF0", "the four bytes replaced are 'subss xmm6, xmm0' (limit - time)");
	my ($bytes) = $src =~ /InstallTreeUpdate\(\).*?nop4\[\] = \{ ([^}]*?) \}/s;
	check(($bytes // "") eq "0x0F, 0x1F, 0x40, 0x00", "... by the four-byte no-operation (" . ($bytes // "none") . ")");
	check(!!scalar($src =~ /REL::safe_write\(code \+ subtractionOffset, nop4, sizeof\(nop4\)\);/), "... written there, the whole of it");
	check(!!scalar($src =~ /\n\tvoid Install\(\)\n\t\{(?:(?!\n\t\}).)*?\n\t\tInstallTreeUpdate\(\);/s), "... and Install() does it");
	$patched = 1;
}
my $still = 0; for my $ms (20, 30, 33, 34.9, 35, 36.5, 41, 60) { my $time = $limit - ($patched ? 0 : $ms - 0.2); $time = 0 if $time < 0; $time = $most if $time > $most; $still++ if $time <= 0.2; printf "      frame %4.1f ms: the trees get %.2f ms\n", $ms, $time }
check(!$still, "the trees move on frames of every length"); print $bad ? "$bad checks fail\n" : "all checks pass\n"; exit($bad ? 1 : 0);
