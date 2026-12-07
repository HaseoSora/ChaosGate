#pragma once
#include <cstdint>

#include "api.h"

namespace cg::host {

// Starts .NET and ChaosGate.Framework on a background thread. Safe to call more than once.
void Start();

// Non-null once the framework has initialised; the table stays valid for the process lifetime.
const api::ManagedApi* Managed();

// Status line for the diagnostics window.
const char* Status();

} // namespace cg::host
