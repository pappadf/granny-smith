# Peeler

**Peeler** is Granny Smith's in-tree C library for unpacking legacy
Macintosh archive and wrapper formats: StuffIt (`.sit` and `.sea`, classic
and StuffIt 5 archives; methods 0, 1, 2, 3, 13 and 15), Compact Pro
(`.cpt`), BinHex 4.0 (`.hqx`), MacBinary (`.bin`), gzip, Zip and tar. Its compression methods and checksums are the codec
library's (`src/codec/`).

The library's documentation — API, emulator integration, build and tests —
is [`docs/guide/peeler.md`](../../docs/guide/peeler.md). The code follows
the project's [style guide](../../docs/guide/STYLE_GUIDE.md). The format
specifications are in
[`docs/reference/formats/`](../../docs/reference/formats/);
[`docs/architecture.md`](docs/architecture.md) gives the library's
conventions (errors, ownership).

Build the stand-alone `peeler` tool with `make` here (it lands in `build/`),
and run its tests with `cd test && ./run_tests.sh`.

## Information Sources

Information about these legacy formats was gathered from numerous sources, including but not limited to:

- [Matthew Russotto's Arsenic Compression Notes](http://www.russotto.net/arseniccomp.html)
- [The Unarchiver Wiki](https://github.com/mietek/theunarchiver/wiki)
- [bzip2 Format Specification](https://github.com/dsnet/compress/blob/master/doc/bzip2-format.pdf) (for BWT algorithm reference)
- [stuffit-rs](https://github.com/benletchford/stuffit-rs) (MIT license)
- [StuffItReader](https://github.com/hughbe/StuffItReader) (MIT license)

## Acknowledgements

- **Matthew Russotto** — for his detailed documentation of the StuffIt Method 15 ("Arsenic") compression format
- **Dag Ågren** — author of [The Unarchiver](https://theunarchiver.com/), whose open-source implementation helped establish community understanding of these formats
- **Stephan Sokolow** — for providing StuffIt test images that were invaluable for validation

## License

This project is licensed under the **MIT License**.

## Trademarks

StuffIt, Compact Pro, BinHex, MacBinary, and other product names mentioned in this project are trademarks or registered trademarks of their respective owners. These names are used solely for identification purposes and do not imply any affiliation with or endorsement by the trademark holders.
