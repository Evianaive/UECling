"""Experimental single-TU Win64 method compilation. No automatic runtime activation."""
from .Source import Fallback, Scope
from .Session import Session, Output, Revision

__all__ = ["Fallback", "Output", "Revision", "Scope", "Session"]
