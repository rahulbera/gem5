# Give pre-v26 ConditionalPredictor checkpoint sections the power state
# that a ClockedObject restores.


def upgrader(cpt):
    """
    ConditionalPredictor is a ClockedObject since gem5 v26 (it was a
    SimObject). A ClockedObject restores its power state, so a checkpoint
    taken before v26 with a conditional predictor fails to restore with
    "Can't unserialize '...conditionalBranchPred:currState'". Give those
    sections the default power state (UNDEFINED, never evaluated), which
    is what a newly built object starts with.
    """
    import re

    for sec in list(cpt.sections()):
        if not re.match(r"^.*\.conditionalBranchPred$", sec):
            continue
        if cpt.has_option(sec, "currState"):
            continue
        cpt.set(sec, "currState", "0")
        cpt.set(sec, "prvEvalTick", "0")
        power = sec + ".power_state"
        if not cpt.has_section(power):
            cpt.add_section(power)
            cpt.set(power, "currState", "0")
            cpt.set(power, "prvEvalTick", "0")
