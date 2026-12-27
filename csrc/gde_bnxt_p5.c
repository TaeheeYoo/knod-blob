// SPDX-License-Identifier: GPL-2.0-or-later
/* The GDE engine on BCM5750x (Thor): KNOD_PERSIST_FMT_BNXT_P5. */
#include "gde.h"
#define BNXT_GEN	5
#include "nic_bnxt.h"

#define GDE_FN(f)	cfn_##f##_bnxt_p5
#include "gde_engine.h"
