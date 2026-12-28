// SPDX-License-Identifier: GPL-2.0-or-later
/* The GDE engine on BCM5760x (Thor2): KNOD_PERSIST_FMT_BNXT_P7. */
#include "gde.h"
#define BNXT_GEN	7
#include "nic_bnxt.h"

#define GDE_FN(f)	cfn_##f##_bnxt_p7
#include "gde_engine.h"
