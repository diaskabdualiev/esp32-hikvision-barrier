#pragma once

#include "barrier_client.h"
#include "event_log.h"

// HTTP: страница "/" и JSON API. Работает в задаче loop(), BLE-команды выполняются синхронно.
void webBegin(BarrierClient* barrier, EventLog* events);
void webLoop();
