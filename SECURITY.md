# Security Policy

## Supported versions

Security fixes are made on `master` and included in the next release. Fixes may be backported to the most recent release when a vulnerability is serious enough.

## Reporting a vulnerability

Please report vulnerabilities privately, in either of these ways:

- **GitHub:** on the repository's **Security** tab, choose **Report a vulnerability**.
- **Email:** write to david@wavpack.com, with "WavPack security" in the subject line.

Do not open a public issue or pull request for a vulnerability.

A useful report includes:

- the version or commit tested (please check current `master` first)
- a minimal input file or program that reproduces the problem
- what happens (for example, sanitizer output) and what you believe the impact is

Please verify findings yourself before reporting. Reports that are unverified, don't reproduce on `master`, or fall outside the scope below may be closed without a detailed response.

## Scope

WavPack's security boundary is **untrusted input data**. These are in scope:

- **The library reading files:** anything a crafted or corrupt file can cause through the decoding API, including opening, decoding, seeking, tags and wrapper data.
- **The command-line programs** (`wavpack`, `wvunpack`, `wvgain`, `wvtag`) processing crafted or corrupt input files.

## Not security vulnerabilities

The library trusts the program that calls it. A calling program that misuses the API can make the library misbehave, and checking for misuse is the calling program's responsibility. The following are **not** treated as vulnerabilities, and pull requests that add checks for them will generally not be accepted:

- **Calling API functions out of the documented order**, for example changing the configuration after `WavpackPackInit()`, packing samples before initializing, or continuing to use a context after a function has reported failure.
- **Invalid arguments:** NULL or invalid pointers, buffers smaller than documented (for example, an error buffer of fewer than 80 characters), and configuration or parameter values outside the ranges described in the library documentation (`doc/WavPack5LibraryDoc.pdf`).
- **Findings that require control of the calling program,** including results from fuzz harnesses that generate arbitrary call sequences or arbitrary parameter values.
- **Code not built by default,** such as the `wvparser` program and debug-only code.

Pull requests whose only purpose is to replace functions like `strcpy()` and `sprintf()`, or to silence compiler, linter or static-analysis warnings, will generally not be accepted unless they fix an actual bug.

Undefined behavior that has no memory-safety impact (for example, an arithmetic overflow whose result is clamped or only produces wrong output) may be reported as an ordinary issue, but it is not a security vulnerability.

In particular, signed integer overflow in the audio sample processing (decorrelation, noise shaping and similar arithmetic on sample values) is intentional. Corrupt files can produce sample values that overflow, and the result is only wrong audio from an already corrupt file. This applies only to corrupt or crafted files: decoding a valid WavPack file involves no undefined behavior of any kind, and any found there is a bug that should be reported. The same is true of encoding: any audio data is valid input as long as the sample values fit the declared sample size (values outside it are an invalid argument, as above), so undefined behavior while encoding is always a bug. Avoiding it would take a large number of casts that make the code harder to read, so WavPack's own sanitizer builds exclude this check (`-fno-sanitize=signed-integer-overflow`). Overflow that affects a size, an offset or an array index is different, and should be reported.

## Fuzzing

Fuzzing WavPack with crafted input files is welcome, and the project's own fuzzers run continuously on [OSS-Fuzz](https://github.com/google/oss-fuzz). If you fuzz the encoding API, please keep the call sequence valid and the parameters within their documented ranges. Crashes outside those limits fall under the cases above.
