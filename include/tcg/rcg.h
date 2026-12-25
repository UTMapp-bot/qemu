/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * RCG, the rich code generator: under TCTI, a guest instruction the front
 * end has a gadget for runs as that one gadget rather than as a gadget for
 * each of its TCG ops. docs/devel/tcg-rcg.rst has the whole picture.
 *
 * tcg_rcg_active() is a constant false in builds without TCTI, so a test of
 * it costs nothing there.
 */

#ifndef TCG_RCG_H
#define TCG_RCG_H

#ifdef CONFIG_TCG_THREADED_INTERPRETER
#define TCG_HAVE_RCG 1

/* Set once, from -accel tcg,rcg=, before any translation. */
extern bool tcg_rcg_enabled;

#define tcg_rcg_active()  tcg_rcg_enabled
#else
#define tcg_rcg_active()  false
#endif

#endif /* TCG_RCG_H */
