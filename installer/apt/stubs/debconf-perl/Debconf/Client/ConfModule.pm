# Sustituto minimo de Debconf::Client::ConfModule para AuroraOS (sin interfaz debconf).
package Debconf::Client::ConfModule;
use strict;
use Exporter 'import';
our @EXPORT_OK = qw(version capb settitle title input go get set reset subst register
  unregister fget fset purge beginblock endblock metaget info progress stop clear);
our %EXPORT_TAGS = (all => \@EXPORT_OK);
our @EXPORT = @EXPORT_OK;
for my $f (@EXPORT_OK) { no strict 'refs'; *{$f} = sub { wantarray ? (0, '') : 0 }; }
1;
