#!/bin/bash -eu
# Builds fuzzer_wvc_seed_corpus.zip (for fuzzer_wvc.cc) from short WAV files: each WAV is
# encoded in hybrid mode with a correction file using a few different options, and each .wv/.wvc
# pair becomes one seed (4-byte little-endian .wv length, .wv data, .wvc data).
#
#   make_wvc_seeds.sh <wavpack program> <output zip> [--blocksize=N] file.wav ... [--blocksize=M] file.wav ...
#
# Keep the WAV files short (a fraction of a second): small seeds fuzz faster, and the small block
# size (2048 samples unless changed with --blocksize= for the files after it) still gives several
# blocks per seed. Mono and stereo files with more blocks are useful too, because multithreaded
# decoding of those works on several blocks at once.

wavpack=$1; zip=$(realpath -m $2); shift 2
tmp=$(mktemp -d)
modes=("-b2.5" "-b3 -h" "-b4 -hh -x3" "-b2 -f" "-b3 --cross-decorr" "-b3.5 -s0.5" "-b5 -h --use-dns" "-b24 -x1")
n=0
blocksize=2048

for wav in "$@"; do
    if [[ $wav == --blocksize=* ]]; then
        blocksize=${wav#--blocksize=}
        continue
    fi

    for i in 0 1 2; do
        mode=${modes[$(( (n * 3 + i) % ${#modes[@]} ))]}
        name=$(basename $wav .wav)_$((n * 3 + i))
        $wavpack -q -y -c --blocksize=$blocksize $mode "$wav" -o $tmp/$name.wv > /dev/null 2>&1 || continue
        python3 -c 'import sys,struct; a=open(sys.argv[1],"rb").read(); b=open(sys.argv[2],"rb").read(); open(sys.argv[3],"wb").write(struct.pack("<I",len(a))+a+b)' \
            $tmp/$name.wv $tmp/$name.wvc $tmp/$name.seed
    done
    n=$((n + 1))
done

mkdir $tmp/fuzzer_wvc_seed_corpus
mv $tmp/*.seed $tmp/fuzzer_wvc_seed_corpus/
rm -f $zip
(cd $tmp && zip -q -r $zip fuzzer_wvc_seed_corpus)
echo "$(ls $tmp/fuzzer_wvc_seed_corpus | wc -l) seeds in $zip"
rm -rf $tmp
