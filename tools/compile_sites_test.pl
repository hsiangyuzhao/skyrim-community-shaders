#!/usr/bin/perl
# (54o) Offline gate: every runtime compile goes through the counted helpers (Util::RuntimeCompile).
#   - D3D12 pipeline states / root signatures: only on lines tagged RT_PSO_HELPER (Backend::CreatePso, CreateRootSig, the start-up workers,
#     the self-test worker). Everything else calls CreatePso / CreateRootSig.
#   - fxc (D3DCompile*): only in src/Utils/D3D.cpp (Util::CompileShader) and src/ShaderCache.cpp (the engine shader cache).
# Comments are ignored. Usage: perl tools/compile_sites_test.pl [repo root]. Exit 0 = pass.
use strict;
use warnings;
use File::Find;

my $root = shift // '.';
my @bad;
my $checked = 0;
find(
	{ no_chdir => 1, wanted => sub {
		return unless /\.(cpp|h|hpp|inl)$/;
		my $path = $File::Find::name;
		(my $rel = $path) =~ s{^\Q$root\E/?}{};
		$rel =~ s{\\}{/}g;
		open(my $fh, '<', $path) or die "$path: $!";
		my $n = 0;
		my $inBlock = 0;
		while (my $line = <$fh>) {
			++$n;
			my $code = $line;
			if ($inBlock) {
				next unless $code =~ s{^.*?\*/}{};
				$inBlock = 0;
			}
			$code =~ s{/\*.*?\*/}{}g;
			if ($code =~ s{/\*.*$}{}) { $inBlock = 1; }
			my $tagged = $line =~ /RT_PSO_HELPER/;
			$code =~ s{//.*$}{};
			if ($code =~ /\b(CreateComputePipelineState|CreateGraphicsPipelineState|CreatePipelineState|CreateRootSignature)\s*\(/ && !$tagged) {
				push @bad, "$rel:$n: direct $1 (use Backend::CreatePso / CreateRootSig)";
			}
			if ($code =~ /\b(D3DCompile|D3DCompile2|D3DCompileFromFile)\s*\(/ && $rel !~ m{(^|/)src/Utils/D3D\.cpp$} && $rel !~ m{(^|/)src/ShaderCache\.cpp$}) {
				push @bad, "$rel:$n: direct $1 (use Util::CompileShader)";
			}
		}
		close $fh;
		++$checked;
	} },
	"$root/src");
print "compile_sites_test: $checked files checked\n";
if (@bad) {
	print "FAIL:\n", map { "  $_\n" } @bad;
	exit 1;
}
print "compile_sites_test: PASS (no compile or pipeline creation outside the counted helpers)\n";
exit 0;
