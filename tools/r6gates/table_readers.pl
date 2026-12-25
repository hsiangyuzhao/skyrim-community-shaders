#!/usr/bin/perl
# table_readers.pl [tree]: every place that reads the lights' table (TracePointLights' Sources, the plugin's pointSources, the selector's per-slot lists)
# and what it does with the lights that have no entry there (the group: PointLightInput::group, records kFamGroupRecord on). A reader that is not in the
# list below, or whose count changed, fails: say what it does with the group's lights, then change the list.
use strict; use File::Find; my $root = $ARGV[0] // '.';
my %known = (
	'src/Features/RayTracing/Shaders/TracePointLightsCS.hlsl' => [ 20, 'ranking and the former water path (Water This Frame off): table only (a slot is for a table light). Group weight, pick, tile mask, early return: both' ],
	'src/Features/RayTracing/Shaders/TraceFogCS.hlsl'         => [ 5, 'fog and water choose among both (FamLightCount / FamLightRecord)' ],
	'src/Features/RayTracing/Shaders/TraceHairCS.hlsl'        => [ 1, 'the lights in the pixel\'s slots; the others read the shared estimate of the surface close behind (VisibilityContract)' ],
	'src/Features/RayTracing/Shaders/RayLibFamilies.hlsli'    => [ 2, 'the header record: how many lights the group has' ],
	'src/Features/RayTracing.cpp'                             => [ 19, 'relevance, carried lights, water gate, fog / water numbers: both. Window openings, beam-like and emitter slot masks (the denoiser\'s, per slot), probe labels, recordings: table only, they are about slots' ],
	'src/Features/RayTracing/LightRec.cpp'                    => [ 2, 'records the old selection only' ],
);
my %seen;
find({ no_chdir => 1, wanted => sub {
	return unless /\.(cpp|h|hlsl|hlsli|inl)$/ && -f; my $p = $File::Find::name; open my $f, '<', $p or return; my $n = 0;
	while (<$f>) { s{//.*}{}; $n++ while /\bSources\[|\bpointSources\[|\bSlotBeams\(\)|\bSlotLabels\(\)|\bEmitterSlots\(\)/g; }
	$p =~ s{^\Q$root\E/}{}; $seen{$p} = $n if $n;
} }, grep { -d } "$root/src/Features", "$root/features", "$root/package/Shaders");
delete $seen{'src/Features/RayTracing/PointLights.h'};  # the lists' own declarations
my $bad = 0;
for my $p (sort keys %{ { %seen, %known } }) {
	my $n = $seen{$p} // 0; my ($want, $how) = @{ $known{$p} // [ 0, 'NOT LISTED' ] }; my $ok = $n == $want; $bad += !$ok;
	printf "%s %-58s %2d reads%s  %s\n", $ok ? 'ok  ' : 'FAIL', $p, $n, $ok ? '' : " (listed: $want)", $how;
}
# The one rule of a light's number in the fog's and the water's bytes, in its two languages.
for my $p ('src/Features/RayTracing/R6Producer.h', 'src/Features/RayTracing/Shaders/RayLibFamilies.hlsli') {
	open my $f, '<', "$root/$p" or die $p; local $/; my $t = <$f>;
	my ($body) = $t =~ /FroxelLightId\([^)]*\)\s*\{(.*?)\n\t?\}/s; my $ok = $body && $body =~ /< 62u \? 65u \+/ && $body =~ /min\(66u \+ [\w.]+, (255u|kFamLightIdNone)\)/;
	$bad += !$ok; printf "%s FroxelLightId in %s\n", $ok ? 'ok  ' : 'FAIL', $p;
}
exit($bad ? 1 : 0);
