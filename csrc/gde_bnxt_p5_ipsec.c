// SPDX-License-Identifier: GPL-2.0-or-later
/* KNOD_PERSIST_FMT_BNXT_P5's crypto pool: its queues' IPsec jobs. */
#include "gde.h"
#define BNXT_GEN	5
#include "nic_bnxt.h"

#define GDE_IPSEC
#define GDE_FN(f)	cfn_##f##_bnxt_p5_ipsec
#include "gde_engine.h"
