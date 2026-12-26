# why.sh: what a request costs with more connections, by how those that slept go on
set -u
cd v; bash ../http-arena/why.sh $(for v in main mainR mainL mainM mainC mainRC mainLC mainMC; do echo $v=$v; done); echo "why exit $? after $SECONDS s"
