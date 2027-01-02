// SPDX-License-Identifier: GPL-2.0-or-later
/* The GDE engine on SFC9x (EF10): KNOD_PERSIST_FMT_SFC_EF10. */
#include "gde.h"
#include "nic_ef10.h"

#define GDE_FN(f)	cfn_##f##_sfc_ef10
#include "gde_engine.h"
