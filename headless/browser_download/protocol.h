// SPDX-License-Identifier: GPL-3.0-or-later
// EglantinePS5 - What the launcher (eglantineps5/browser_download.cpp) and the browser helper
// (helper.c) say to each other, in lines, over the connection the console's ELF loader hands to it.
//
//   app     EGBDL1                       the first line
//           name <file name>             when it is known
//           extensions zip,7z,rar
//           app <process ID>             the launcher's own
//           seconds <1-1800>             above 300: at an easier pace
//           go
//   helper  armed <links there before>   now the page may be opened
//           alive                        at least every few seconds
//           found <address>              each new one that may be a file
//           watching                     the browser's process is there and is read
//           built                        the page made something itself (blob:), perhaps the file
//           pass <n>                     all of the browser's memory was gone through once more
//           nothing <reason>             the watching is over: time, budget, twice, unreadable
//           note <text>                  for the log
//   app     back <way>                   watch.h, watch_way
//   helper  did <way> <answer> <text>
//   app     bye                          the helper exits
//
// When the launcher is gone (it crashed or was closed), the helper closes the browser it had opened
// and exits.
#ifndef EGLANTINE_BROWSER_PROTOCOL_H
#define EGLANTINE_BROWSER_PROTOCOL_H

#define BROWSER_HELLO "EGBDL1"
#define BROWSER_SECONDS 300
#define BROWSER_LONG 1800 /* for a page where the player signs in and looks around first */
#define BROWSER_FOUND 48 /* links told in one session */

#endif
