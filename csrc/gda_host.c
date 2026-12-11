// SPDX-License-Identifier: GPL-2.0-or-later
/* The GDA engine with no NIC: a knod pair's frames, KNOD_PERSIST_FMT_HOST. */
#include "gda.h"
#include "nic_host.h"

#define GDA_FN(f)	cfn_##f##_host
#include "gda_engine.h"
