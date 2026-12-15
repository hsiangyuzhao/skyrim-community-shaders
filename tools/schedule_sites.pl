#!/usr/bin/perl
# (S3.3 C8) The RT getters' call sites for tools/schedule_test.cpp (B): every GetShader / GetShaderDefined / direct Util::CompileShader of
# src/Features/RayTracing*.cpp and src/Features/RayTracing/*.cpp, one "file|defines" line each ("*" = defines built at run time).
# The generic sites (the getters themselves, PointV2PassShader's planned passes, PrewarmCompile's table-driven call) pass a variable path
# and are skipped: their keys come from PointV2Plan::Build / Prewarm::kRows. Usage: perl tools/schedule_sites.pl <src dir> > sites.txt
use strict;
use warnings;

my $src = shift or die "usage: schedule_sites.pl <src dir>\n";
my @files = (glob("$src/Features/RayTracing*.cpp"), glob("$src/Features/RayTracing/*.cpp"));
my %seen;
for my $file (@files) {
	open my $fh, '<', $file or die "$file: $!";
	local $/;
	my $text = <$fh>;
	close $fh;
	$text =~ s/\r//g;
	# Named path constants (const wchar_t* kFilter = L"Data\\Shaders\\RayTracing\\RTAOFilterCS.hlsl";).
	my %paths;
	while ($text =~ /const\s+wchar_t\*\s+(\w+)\s*=\s*L"[^"]*\\\\([A-Za-z0-9_]+\.hlsl)"/g) {
		$paths{$1} = $2;
	}
	# GetShader(member, path, "label") and GetShaderDefined(member, path, "label", defines)
	while ($text =~ /\bGetShader(Defined)?\(\s*(\w+)\s*,\s*(L"[^"]*"|\w+(?:\.c_str\(\))?)\s*,\s*("[^"]*"|\w+(?:\.c_str\(\))?)\s*(?:,\s*("[^"]*"|nullptr|[\w.]+(?:\(\))?)\s*)?\)/g) {
		my ($defined, $member, $path, $label, $defs) = ($1, $2, $3, $4, $5);
		next if $member eq 'a_shader' || $member eq 'slot';  # the getters themselves, the planned passes, the table-driven prewarm
		my $f;
		if ($path =~ /^L"[^"]*\\\\([A-Za-z0-9_]+\.hlsl)"$/) {
			$f = $1;
		} elsif (exists $paths{$path}) {
			$f = $paths{$path};
		} else {
			print STDERR "schedule_sites: unresolved path $path in $file\n";
			$f = "?";
		}
		my $d = '';
		if (defined $defined && defined $defs) {
			if ($defs eq 'nullptr') {
				$d = '';
			} elsif ($defs =~ /^"([^"]*)"$/) {
				$d = $1;
			} else {
				$d = '*';
			}
		}
		my $line = "$f|$d";
		print "$line\n" unless $seen{$line}++;
	}
	# Direct compiles: Util::CompileShader(L"...X.hlsl", {} or defines, ...)
	while ($text =~ /Util::CompileShader\(\s*(L"[^"]*"|\w+)\s*,\s*(\{\}|\w+)/g) {
		my ($path, $defs) = ($1, $2);
		next unless $path =~ /^L"[^"]*\\\\([A-Za-z0-9_]+\.hlsl)"$/;
		my $line = "$1|" . ($defs eq '{}' ? '' : '*');
		print "$line\n" unless $seen{$line}++;
	}
}
