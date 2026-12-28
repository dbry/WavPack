////////////////////////////////////////////////////////////////////////////
//                           **** WAVPACK ****                            //
//                  Hybrid Lossless Wavefile Compressor                   //
//                Copyright (c) 1998 - 2026 David Bryant.                 //
//                          All Rights Reserved.                          //
//      Distributed under the BSD Software License (see license.txt)      //
////////////////////////////////////////////////////////////////////////////

// sandbox.h

#ifndef SANDBOX_H
#define SANDBOX_H

// Once the command-line programs know which files they are going to use, and
// before they parse any of them, they can give up access to everything else.
// Call the "allow" functions for everything needed and then sandbox_enter().
// This only does something on Linux; elsewhere these are empty.

// It's left out of AddressSanitizer builds because the leak check at the end
// needs access to other things.

#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define SANDBOX_ASAN
#endif
#elif defined(__SANITIZE_ADDRESS__)
#define SANDBOX_ASAN
#endif

#if defined(ENABLE_SANDBOX) && defined(__linux__) && !defined(SANDBOX_ASAN)
#include <sys/syscall.h>
#ifdef SYS_landlock_create_ruleset
#define HAVE_SANDBOX
#endif
#endif

#ifdef HAVE_SANDBOX
int sandbox_allow_input (const char *filename);         // read this file, returns FALSE if we can't
void sandbox_allow_delete (const char *filename);       // delete files from the directory containing this one
void sandbox_allow_output (const char *filename);       // write this file (or a temp file next to it)
void sandbox_allow_output_base (const char *filename);  // same, but the filename extension is not known yet
void sandbox_enter (void);
#else
#define sandbox_allow_input(filename) (1)
#define sandbox_allow_delete(filename) do { } while (0)
#define sandbox_allow_output(filename) do { } while (0)
#define sandbox_allow_output_base(filename) do { } while (0)
#define sandbox_enter() do { } while (0)
#endif

#endif
