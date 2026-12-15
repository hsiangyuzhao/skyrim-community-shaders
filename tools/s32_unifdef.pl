#!/usr/bin/perl
# (S3.2 C7) unifdef for the Penumbra v2 shaders: resolves the given macros to defined (-D) / undefined (-U) in the #if / #ifdef / #ifndef /
# #elif / #else / #endif structure of a file; conditionals over other macros stay as they are (a mixed condition is simplified). The
# result preprocesses (fxc /P) to the same text as the original with the same -D set on the command line (s32-definitions S32.5).
# Usage: perl tools/s32_unifdef.pl -D PL_STAB -U PL_COUNT ... file.hlsl   (in place; CRLF kept)
use strict;
use warnings;

my (%val, @files);
while (@ARGV) {
	my $a = shift @ARGV;
	if ($a eq '-D') { $val{ shift @ARGV } = 1; }
	elsif ($a eq '-U') { $val{ shift @ARGV } = 0; }
	else { push @files, $a; }
}
die "no file\n" unless @files;

# Expression: tokens defined(X) / defined X / ! / && / || / ( / ) / other atoms. Result: [kind, text] with kind 1 / 0 / 'E'.
sub parse_expr {
	my ($s) = @_;
	my @t;
	while (length $s) {
		if ($s =~ s/^\s+//) { next; }
		if ($s =~ s/^defined\s*\(\s*(\w+)\s*\)//) { push @t, [ 'def', $1 ]; next; }
		if ($s =~ s/^defined\s+(\w+)//) { push @t, [ 'def', $1 ]; next; }
		if ($s =~ s/^(&&|\|\||!|\(|\))//) { push @t, [ 'op', $1 ]; next; }
		if ($s =~ s/^([^\s()!&|]+)//) { push @t, [ 'atom', $1 ]; next; }
		die "cannot parse: $s\n";
	}
	my $i = 0;
	my ($or, $and, $unary);
	$or = sub {
		my $l = $and->();
		while ($i < @t && $t[$i][0] eq 'op' && $t[$i][1] eq '||') {
			$i++;
			my $r = $and->();
			if ($l->[0] eq '1' || $r->[0] eq '1') { $l = [ '1', '' ]; }
			elsif ($l->[0] eq '0') { $l = $r; }
			elsif ($r->[0] eq '0') { }
			else { $l = [ 'E', "$l->[1] || $r->[1]", 'or' ]; }
		}
		return $l;
	};
	$and = sub {
		my $l = $unary->();
		while ($i < @t && $t[$i][0] eq 'op' && $t[$i][1] eq '&&') {
			$i++;
			my $r = $unary->();
			if ($l->[0] eq '0' || $r->[0] eq '0') { $l = [ '0', '' ]; }
			elsif ($l->[0] eq '1') { $l = $r; }
			elsif ($r->[0] eq '1') { }
			else { $l = [ 'E', paren($l) . " && " . paren($r), 'and' ]; }
		}
		return $l;
	};
	$unary = sub {
		my $tok = $t[ $i++ ] // die "unexpected end\n";
		if ($tok->[0] eq 'op' && $tok->[1] eq '!') {
			my $x = $unary->();
			return $x->[0] eq 'E' ? [ 'E', "!" . paren($x), 'not' ] : [ $x->[0] eq '1' ? '0' : '1', '' ];
		}
		if ($tok->[0] eq 'op' && $tok->[1] eq '(') {
			my $x = $or->();
			my $c = $t[ $i++ ] // die "missing )\n";
			die "missing )\n" unless $c->[0] eq 'op' && $c->[1] eq ')';
			return $x->[0] eq 'E' ? [ 'E', "($x->[1])", 'atom' ] : $x;
		}
		if ($tok->[0] eq 'def') {
			return exists $val{ $tok->[1] } ? [ $val{ $tok->[1] } ? '1' : '0', '' ] : [ 'E', "defined($tok->[1])", 'atom' ];
		}
		return [ 'E', $tok->[1], 'atom' ];
	};
	my $r = $or->();
	die "trailing tokens\n" if $i < @t;
	return $r;
}
sub paren { my ($x) = @_; return ($x->[2] // 'atom') eq 'or' ? "($x->[1])" : $x->[1]; }
sub touches { my ($e) = @_; for my $m (keys %val) { return 1 if $e =~ /\b\Q$m\E\b/; } return 0; }

for my $file (@files) {
	open my $h, '<', $file or die "$file: $!\n";
	binmode $h;
	my @lines = <$h>;
	close $h;
	my $eol = (@lines && $lines[0] =~ /\r\n$/) ? "\r\n" : "\n";
	my @out;
	# Frame: skip (inside a dropped region: count only), kept (the directive chain is output), taking (this branch's lines are output),
	# taken (a resolved branch was taken), drop_rest (kept chain whose resolved-true #elif became #else: the rest dropped).
	my @st;
	my $emit = sub { return !grep { !$_->{taking} } @st; };
	my ($resolved, $changed) = (0, 0);
	for my $line (@lines) {
		(my $body = $line) =~ s/\r?\n$//;
		if ($body =~ /^(\s*#\s*)(if|ifdef|ifndef|elif|else|endif)\b(.*)$/) {
			my ($pre, $kw, $rest) = ($1, $2, $3);
			my $comment = '';
			($rest, $comment) = ($1, $2) if $rest =~ /^(.*?)(\s*\/\/.*)$/;
			if ($kw eq 'if' || $kw eq 'ifdef' || $kw eq 'ifndef') {
				my $outer = $emit->();
				my $expr = $kw eq 'ifdef' ? "defined($rest)" : $kw eq 'ifndef' ? "!defined($rest)" : $rest;
				$expr =~ s/defined\(\s*(\w+)\s*\)/defined($1)/g;
				my $e = $outer ? parse_expr($expr) : [ 'E', $expr ];
				if (!$outer) { push @st, { skip => 1, taking => 0 }; next; }
				if ($e->[0] eq 'E') {
					push @st, { kept => 1, taking => 1 };
					if (touches($rest)) { push @out, "${pre}if $e->[1]$comment$eol"; $changed++; }
					else { push @out, $line; }
				} else {
					push @st, { kept => 0, taking => $e->[0] eq '1' ? 1 : 0, taken => $e->[0] eq '1' ? 1 : 0 };
					$resolved++;
				}
				next;
			}
			die "$file: #$kw without #if\n" unless @st;
			my $f = $st[-1];
			if ($f->{skip}) { pop @st if $kw eq 'endif'; next; }
			# (A frame that is not a skip frame was pushed while everything outside it was emitted: that cannot change inside it.)
			if ($kw eq 'elif') {
				if ($f->{drop_rest}) { $f->{taking} = 0; next; }
				my $e = parse_expr($rest);
				if ($f->{kept}) {
					if ($e->[0] eq '1') { push @out, "${pre}else$comment$eol"; $f->{taking} = 1; $f->{drop_rest} = 1; $changed++; }
					elsif ($e->[0] eq '0') { $f->{taking} = 0; $changed++; }
					else { push @out, touches($rest) ? "${pre}elif $e->[1]$comment$eol" : $line; $f->{taking} = 1; }
				} elsif ($f->{taken}) { $f->{taking} = 0; }
				elsif ($e->[0] eq '1') { $f->{taking} = 1; $f->{taken} = 1; }
				elsif ($e->[0] eq '0') { $f->{taking} = 0; }
				else { push @out, "${pre}if $e->[1]$comment$eol"; $f->{kept} = 1; $f->{taking} = 1; $changed++; }
			} elsif ($kw eq 'else') {
				if ($f->{drop_rest}) { $f->{taking} = 0; }
				elsif ($f->{kept}) { push @out, $line; $f->{taking} = 1; }
				else { $f->{taking} = $f->{taken} ? 0 : 1; $f->{taken} = 1; }
			} else {
				push @out, $line if $f->{kept};
				pop @st;
			}
			next;
		}
		push @out, $line if $emit->();
	}
	die "$file: unbalanced #if\n" if @st;
	open $h, '>', $file or die;
	binmode $h;
	print $h @out;
	close $h;
	printf "%s: %d conditionals resolved, %d rewritten, %d -> %d lines\n", $file, $resolved, $changed, scalar @lines, scalar @out;
}
