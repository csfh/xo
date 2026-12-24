#!/usr/bin/env perl
# runtime/regex/tables.pl - Writes tables.h from the Unicode data perl ships.
#
#   perl runtime/regex/tables.pl > runtime/regex/tables.h
#
# A set of code points is stored as a count and then, for each range, the gap
# before it and its length less one, all as base-128 varints.

use strict;
use warnings;
use Unicode::UCD qw(prop_invlist prop_invmap prop_values prop_value_aliases prop_aliases);

my (@data, %offset_of, %sets);

sub varint {
    my ($n) = @_;
    my @out;
    while ($n >= 128) {
        push @out, ($n & 127) | 128;
        $n >>= 7;
    }
    return (@out, $n);
}

# Adds a set, given as an inversion list, under each of the names.
sub add_set {
    my ($prefix, $names, @list) = @_;
    push @list, 0x110000 if @list % 2;
    my @bytes = varint(@list / 2);
    my $at = 0;
    for (my $i = 0; $i < @list; $i += 2) {
        push @bytes, varint($list[$i] - $at), varint($list[ $i + 1 ] - $list[$i] - 1);
        $at = $list[ $i + 1 ];
    }
    my $key = join ',', @bytes;
    if (!defined $offset_of{$key}) {
        $offset_of{$key} = @data;
        push @data, @bytes;
    }
    for my $name (@$names) {
        (my $norm = lc $name) =~ s/[ _-]//g;
        $sets{"$prefix$norm"} //= $offset_of{$key};
    }
}

# General categories go before the other names, as `sc` and `lc` name both.
add_set('', ['any'], 0);
add_set('', ['ascii'], 0, 128);
add_set('', ['assigned'], prop_invlist('Assigned'));
add_set('', [prop_value_aliases('gc', $_), $_], prop_invlist("gc=$_")) for prop_values('gc');
add_set('', [prop_aliases($_)], prop_invlist($_)) for qw(
    ASCII_Hex_Digit Alphabetic Bidi_Control Bidi_Mirrored Case_Ignorable Cased
    Changes_When_Casefolded Changes_When_Casemapped Changes_When_Lowercased
    Changes_When_Titlecased Changes_When_Uppercased Dash Default_Ignorable_Code_Point
    Deprecated Diacritic Emoji Emoji_Component Emoji_Modifier Emoji_Modifier_Base
    Emoji_Presentation Extended_Pictographic Extender Grapheme_Base Grapheme_Extend
    Hex_Digit IDS_Binary_Operator IDS_Trinary_Operator ID_Continue ID_Start Ideographic
    Join_Control Logical_Order_Exception Lowercase Math Noncharacter_Code_Point
    Pattern_Syntax Pattern_White_Space Prepended_Concatenation_Mark Quotation_Mark Radical
    Regional_Indicator Sentence_Terminal Soft_Dotted Terminal_Punctuation Unified_Ideograph
    Uppercase Variation_Selector White_Space XID_Continue XID_Start);
for my $prop (qw(sc scx)) {
    add_set("$prop=", [prop_value_aliases($prop, $_), $_], prop_invlist("$prop=$_"))
        for prop_values($prop);
}

# The POSIX classes, and what \v stands for.
add_set('=', [lc], prop_invlist("XPosix$_"))
    for qw(Alnum Alpha Blank Cntrl Digit Graph Lower Print Punct Space Upper Word XDigit);
add_set('=', ['ascii'], 0, 128);
add_set('=', ['vertspace'], prop_invlist('VertSpace'));

# Case folding: every character with each other one that folds the same way.
my ($starts, $maps, undef, undef) = prop_invmap('Simple_Case_Folding');
my %class;
for my $i (0 .. $#$starts) {
    next if !$maps->[$i];
    for my $c ($starts->[$i] .. $starts->[ $i + 1 ] - 1) {
        push @{ $class{ $maps->[$i] + $c - $starts->[$i] } }, $c;
    }
}
my @pairs;
for my $to (keys %class) {
    my @all = ($to, @{ $class{$to} });
    for my $c (@all) {
        push @pairs, map { [ $c, $_ - $c ] } grep { $_ != $c } @all;
    }
}
# As runs of characters `stride` apart that lie equally far from their other case.
my (@runs, %open);
for my $p (sort { $a->[0] <=> $b->[0] || $a->[1] <=> $b->[1] } @pairs) {
    my ($c, $delta) = @$p;
    my $run = $open{$delta};
    my $gap = $run ? $c - $run->{hi} : 0;
    if ($run && ($run->{stride} ? $gap == $run->{stride} : $gap <= 2)) {
        @$run{qw(hi stride)} = ($c, $gap);
        next;
    }
    push @runs, $open{$delta} = { lo => $c, hi => $c, stride => 0, delta => $delta };
}

print <<"END";
/*
 * runtime/regex/tables.h - Unicode @{[Unicode::UCD::UnicodeVersion()]} data, written by tables.pl. Do not edit.
 */

/* Sets of code points; see tables.pl for the format. */
static const uint8_t set_data[] = {
END
while (my @line = splice @data, 0, 24) {
    print '    ', join(',', @line), ",\n";
}
print "};\n\n/* Sorted by name. */\nstatic const struct {\n    const char *name;\n",
    "    uint32_t offset;\n} set_names[] = {\n";
print "    {\"$_\", $sets{$_}},\n" for sort keys %sets;
print "};\n\n/* The characters lo, lo + stride, .. hi have another case `delta` away. Sorted by lo. */\n",
    "static const struct {\n    uint32_t lo;\n    uint32_t hi;\n    uint32_t stride;\n",
    "    int32_t delta;\n} case_runs[] = {\n";
printf "    {%d, %d, %d, %d},\n", $_->{lo}, $_->{hi}, $_->{stride} || 1, $_->{delta} for @runs;
print "};\n";
