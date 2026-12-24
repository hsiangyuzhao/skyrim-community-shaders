# perl tools/scene_exits.pl <tree> [--write]
# Every place that can leave a shape, a reference or a character out of the ray-traced scene, against the approved list (tools/scene_exits.txt):
#  - in the files below, each early exit with its condition, each line that names a reason (Why::), and each line that reads what a hidden rule would
#    read: a radius, a distance, a name, a form type, a count limit, the bounds of a loop;
#  - the trace shaders (every Shaders\*.hlsl that traces a ray) against RayTracingRelevance::kRayKinds.
# A line that is new or gone fails: whoever adds one says here what it is for (--write, and the list goes through review). Exit code: 0 as approved.
use strict; use warnings;
my ($tree, $write) = @ARGV; $tree //= '.'; my $rt = "$tree/src/Features/RayTracing"; my ($here) = $0 =~ m{^(.*)[/\\]}; my $list = "$here/scene_exits.txt";
my @files = map { "$rt/$_" } qw(Scene.cpp Scene.h SceneWalk.h SceneTable.h Characters.cpp CharacterCore.cpp SceneCore.cpp SnapshotParts.cpp CasterFilter.cpp);
my @out;
for my $file (@files) {
	(my $short = $file) =~ s{.*/}{};
	my $in; if (!open $in, '<:raw', $file) { push @out, "$short | - | missing file"; next }
	my $function = '-'; my $before = ''; my $comment = 0;
	while (my $line = <$in>) {
		$line =~ s/\r?\n$//; $line =~ s{//.*$}{}; if ($comment) { next unless $line =~ s{^.*?\*/}{}; $comment = 0 } $line =~ s{/\*.*?\*/}{}g; $comment = 1 if $line =~ s{/\*.*$}{};
		(my $text = $line) =~ s/^\s+|\s+$//g; $text =~ s/\s+/ /g; next if $text eq '';
		$function = $1 if $line =~ /^\t{0,2}[^\t#].*?\b([\w~]+(?:::[\w~]+)*)\([^;]*$/ && $line !~ /^\t+(?:if|for|while|switch|return|else|case)\b/ && $line !~ /[;=]\s*$/;
		my $exit = $text =~ /\b(?:continue|break);|\breturn\b(?! *\{? *$)/;
		my $reason = $text =~ /\bWhy::|\bLeft\(/;
		my $hidden = $text =~ /\bradius\b|[dD]istance|Squared|->name\b|\bname\b|FormType|FormID|\bsize\(\) *[<>]=? *\d|[<>]=? *k\w*(?:Max|Limit|Cap|Most|Count)\w*|\d\.?\d*f\b.*[<>]|[<>].*\d\.\d*f\b/;
		my $loop = $text =~ /^(?:\} )?(?:for|while) \(/;
		if ($exit || $reason || $hidden || $loop) {
			my $condition = $exit && $text !~ /\bif\b/ && $before =~ /^(?:\} )?(?:else )?(?:if|for|while|case|default)\b/ ? "$before => " : '';
			push @out, "$short | $function | $condition$text";
		}
		$before = $text;
	}
}
# the trace shaders
my $table = ''; if (open my $in, '<:raw', "$rt/Relevance.h") { local $/; $table = <$in> }
my %named = map { $_ => 1 } $table =~ /\{ Rays::\w+, [^}]*?"(\w+)" \}/g;
my %traces;
for my $file (glob("$rt/Shaders/*.hlsl")) {
	open my $in, '<:raw', $file or next; local $/; my $text = <$in>; (my $name = $file) =~ s{.*/|\.hlsl$}{}g;
	next if $name eq 'SelfTestCS';  # a triangle of its own, not the scene
	$traces{$name} = 1 if $text =~ /TraceRayInline|RayLib\w*\.(?:hlsli|inl)|Visibility\.hlsli/ && $text =~ /RaytracingAccelerationStructure|TraceRayInline|LightVisibility|ClosestHit/;
}
my $bad = 0;
for my $name (sort keys %traces) { if (!$named{$name}) { print "a trace shader that kRayKinds does not name: $name\n"; $bad = 1 } }
for my $name (sort keys %named) { if (!$traces{$name}) { print "kRayKinds names a shader that traces nothing: $name\n"; $bad = 1 } }
print scalar(keys %traces), " trace shaders\n";
if ($write) { open my $o, '>:raw', $list or die $list; print $o "$_\n" for @out; print scalar(@out), " lines written\n"; exit $bad }
my %approved; my %now; if (open my $in, '<:raw', $list) { while (<$in>) { s/\r?\n$//; $approved{$_}++ } } else { print "no list\n"; exit 1 }
$now{$_}++ for @out;
for my $line (sort keys %now) { my $n = $now{$line} - ($approved{$line} // 0); if ($n > 0) { print "new:  $line\n"; $bad = 1 } }
for my $line (sort keys %approved) { my $n = $approved{$line} - ($now{$line} // 0); if ($n > 0) { print "gone: $line\n"; $bad = 1 } }
print scalar(@out), " places, ", ($bad ? "NOT as approved\n" : "as approved\n");
exit $bad;
