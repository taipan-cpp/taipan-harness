# libs/harness_core — Cordis-like microkernel placeholder (Wave 4.2b).
#
# Wave 4.2a extracted the streaming LLM client out of this directory into the
# autonomous libs/taipan_llm (taipan::llm). The lightweight Context/EventBus/
# ServiceRegistry/IPlugin microkernel lands here in Wave 4.2b; until then this
# directory carries no targets and no sources. INTENTS.md §2 holds: nothing in
# this directory is linked by libs/taipan_mcp, libs/taipan_llm or
# libs/taipan_watchdog (those three stay fully autonomous).

cmake_minimum_required(VERSION 3.30)