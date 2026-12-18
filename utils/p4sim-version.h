/*
 * Copyright (c) 2026 TU Dresden
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Authors: Mingyu Ma <mingyu.ma@tu-dresden.de>
 */

#ifndef P4SIM_VERSION_H
#define P4SIM_VERSION_H

/**
 * \file
 * \ingroup p4sim
 * The version of P4sim, for code that builds on it: it can check the version
 * when it compiles, and write it into its results.
 *
 * \code
 * #include "ns3/p4sim-version.h"
 * #if !P4SIM_VERSION_AT_LEAST(2, 4, 0)
 * #error "needs P4sim 2.4.0 or later"
 * #endif
 * std::cout << "P4sim " << P4SIM_VERSION_STRING << std::endl;
 * \endcode
 *
 * In a release, the numbers are the release's and P4SIM_VERSION_DEV is 0. On
 * main between two releases, the numbers are those of the last release and
 * P4SIM_VERSION_DEV is 1: the code has changes after that release. A release
 * sets the numbers and P4SIM_VERSION_DEV 0 in the commit that it tags, and the
 * next commit on main sets P4SIM_VERSION_DEV back to 1. The test suite p4sim
 * checks that P4SIM_VERSION_STRING matches the numbers.
 */

/// The major version
#define P4SIM_VERSION_MAJOR 3
/// The minor version
#define P4SIM_VERSION_MINOR 0
/// The patch version
#define P4SIM_VERSION_PATCH 0
/// 1 for the code on main after the release above, 0 in a release
#define P4SIM_VERSION_DEV 1

/// "MAJOR.MINOR.PATCH", and "+dev" after it on main between releases
#define P4SIM_VERSION_STRING "3.0.0+dev"

/// The version as one number, MAJOR * 10000 + MINOR * 100 + PATCH (30000 for 3.0.0)
#define P4SIM_VERSION_NUMBER                                                                       \
    (P4SIM_VERSION_MAJOR * 10000 + P4SIM_VERSION_MINOR * 100 + P4SIM_VERSION_PATCH)

/// Whether this P4sim is version \p major.\p minor.\p patch or later (or main after it)
#define P4SIM_VERSION_AT_LEAST(major, minor, patch)                                                \
    (P4SIM_VERSION_NUMBER >= (major) * 10000 + (minor) * 100 + (patch))

#endif // P4SIM_VERSION_H
