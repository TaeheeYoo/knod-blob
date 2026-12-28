// SPDX-License-Identifier: GPL-2.0-or-later
/* The GDE engine with no NIC: a knod pair's frames, KNOD_PERSIST_FMT_HOST. */
#include "gde.h"
#include "nic_host.h"

#define GDE_FN(f)	cfn_##f##_host
#include "gde_engine.h"
