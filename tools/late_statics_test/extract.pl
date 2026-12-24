# extract.pl <source tree> <output directory>: the scene's own functions and types, word for word, for test.cpp.
use strict; use warnings; my ($t, $o) = @ARGV;
sub slurp { local $/; open my $f, "<:raw", $_[0] or die "$_[0]: $!"; my $s = <$f>; $s =~ s/\r\n/\n/g; $s }
sub put { open my $f, ">:raw", "$o/$_[0]" or die; print $f $_[1] }
my $cpp = slurp("$t/src/Features/RayTracing/Scene.cpp"); my $h = slurp("$t/src/Features/RayTracing/Scene.h"); my $rt = slurp("$t/src/Features/RayTracing.cpp");
my $fix = slurp("$t/src/EngineFixes/UpstreamEngineFixes.cpp");
# a member function: from its first line to the closing brace at the same indent
sub fn { my ($n, $optional) = @_; $cpp =~ /^(\t(?:[\w:<>&\*\[\] ,]+ )?\*?Scene::\Q$n\E\([^;{]*?\n?[^;{]*?\n\t\{\n.*?^\t\}\n)/ms or do { return "" if $optional; die "no Scene::$n" }; $1 }
sub range { my ($s, $a, $b) = @_; my $i = index $s, $a; my $j = index $s, $b, $i; die "no range $a" if $i < 0 || $j < 0; substr $s, $i, $j - $i }
my $new = $h =~ /StaticMerge\.h/;
my ($statics) = $h =~ /(\t\t\/\/ Statics with instances of their own[^\n]*\n.*?)\t\};\n\}/s or die "no ownStatics_";
my $clock = $h =~ /(\t\tstruct WindClock\n.*?windShareK_, windShareRate_;\n)/s ? "$1" : "";
put("types.inl", range($h, "\tstruct SkipCounts\n", "\tclass Scene\n"));
put("cell.inl", range($h, "\t\t/// A hidden node a walk met, and whose 3D it is in.\n", "\t\tvoid Release(RayTracingRT::Backend& a_backend, Cell& a_cell);\n")
	. range($h, "\t\tstruct ObjectRef\n", "\t\tvoid UpdateObjects(") . range($h, "\t\tstruct TrackedEntry\n", "\t\tvoid IndexGeometry(")
	. range($h, "\t\tstruct WindInstance\n", "\t\t// (S1.1a) Its plain state is SceneCore's ShapeState")
	. "$statics$clock");
my $frames = $cpp =~ /(\t\tconstexpr std::uint32_t kRecaptureFrames = [^\n]*\n)/ ? $1 : die;
put("functions.inl", "namespace\n{\n" . ($cpp =~ /(\t\tconstexpr std::size_t kValidatePerFrame = [^\n]*\n)/)[0] . ($cpp =~ /(\t\tconstexpr std::uint32_t kSettleFrames = [^\n]*\n)/)[0] . $frames . "}\n"
	. join("\n", (map { fn($_) } qw(Unhidden CaptureRef Settle SettleAll SettleBaked UpdateObjects Gather Update CapturedCellOf GetInteriorBounds GetInteriorRect GetLoadedRect Validate UpdateWindPoses)),
		map { fn($_, 1) } qw(TakeOver CountStatics UpdateWindSharedRate)));
# When does the frame-start step run indoors, and is there an engine fix that keeps the trees moving on long frames?
$rt =~ /const bool earlyIndoors = ([^;]+);/ or die "no earlyIndoors"; (my $early = $1) =~ s/interior && InteriorWanted\(\) && //;
put("frame.inl", "#define EARLY_INDOORS(scene, interiorRect) ($early)\n#define TREES_ON_LONG_FRAMES " . ($fix =~ /void InstallTreeUpdate\(\)/ ? 1 : 0) . "\n#define MERGES " . ($new ? 1 : 0) . "\n");
