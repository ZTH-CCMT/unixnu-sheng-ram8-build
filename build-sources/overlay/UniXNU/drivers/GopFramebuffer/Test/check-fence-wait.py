#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compatibility entry point for the integrated display production-method regressions.

Kernel full-page alias/fence tests are maintained separately by Adreno740.
"""
from pathlib import Path
import runpy
runpy.run_path(str(Path(__file__).with_name('check-integration-safety.py')), run_name='__main__')
