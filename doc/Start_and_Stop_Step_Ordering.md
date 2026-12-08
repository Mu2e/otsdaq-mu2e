# Start and Stop: How the Steps Are Ordered Across Subsystems

Audience: software developers adding or changing a front-end, a ROC or a supervisor that takes part in Start or Stop.
Written 2026-12-08. The Stop part is new on that day and was not yet compiled or run when this was written.

## Short answer

- **Start:** every object says the earliest step at which it is ready for events. The top-level Gateway takes the
  largest answer. The CFO starts event generation at that step.
- **Stop:** every object says the step by which it is ready for events to stop. The top-level Gateway takes the
  largest answer. The CFO stops event generation at that step, the DTCs and the STM DAQ stop one step later,
  and the artdaq processes stop one step after those.

| Stop step (S = largest value declared in the system, 0 if nobody declares one) | Who acts |
|---|---|
| 0 ... S-1 | Objects that declared a value do their work before events stop. Everybody else waits. |
| S | CFO front-end stops event generation. |
| S + 1 | DTC front-ends stop (and stop their ROCs). The STM DAQ supervisor stops its readout. |
| S + 1 + `OTS_ARTDAQ_STOP_ITERATION_OFFSET` | ARTDAQSupervisors stop artdaq. Mu2e sets the variable to 1, so this is S + 2. |

Example: one ROC returns 2. Then the CFO stops events at step 2, the DTCs and the STM DAQ stop at step 3 and
artdaq stops at step 4.

## What a step is

The top-level Gateway sends a transition (Start, Stop, ...) to all subsystems. A supervisor that needs more time
answers that it wants another step. When all have answered, the Gateway sends the same transition again to
everybody, with the step number one higher. This repeats until nobody asks for another step.

So a step is a point where all subsystems are known to have finished the step before. Inside one step there is no
guaranteed order between two subsystems. Inside one Gateway the order is by priority (lower number first).

Two functions hide the difference between running under a top-level Gateway and running alone
(available in every front-end, ROC and supervisor):

| Function | Meaning |
|---|---|
| `getSubsystemSyncStepIndex()` | The current step number, starting at 0. |
| `indicateSubsystemSyncStepWork()` | "Call me again at the next step." |

An object that has to wait for step N does this at the top of its `start()` or `stop()`:

```cpp
if(getSubsystemSyncStepIndex() < N)
{
	indicateSubsystemSyncStepWork();
	return;
}
```

## Start

### 1. Declare

Any state machine object (front-end, ROC, ...) can override

```cpp
unsigned int getMinReadyForEventGenerationStartIteration(void) const override;
```

It returns the earliest Start step at which this object is ready for events. The default is 0.

| Object | Returns | Why |
|---|---|---|
| CFO front-end | 2 | Needs one step for its SoftReset before the run plan starts. |
| DTC front-end | the largest of 3 and its ROCs' values | Step 0 SoftReset and start ROCs, step 1 artdaq starts, step 2 final SoftReset. |
| ROC | 0 unless overridden | |

### 2. Collect

Before the Gateway sends Start, it asks everybody and keeps the largest value:

- local supervisors: SOAP `MinReadyForEventGenerationStartIterationRequest`, reply parameter `MinIteration`;
- remote subsystem Gateways: UDP `GetMinEventGenStartIteration`.

The result goes out with the Start message (SOAP parameter `MinReadyForEventGenerationStartIteration`, and
`MinReadyForEventGenerationStartIteration:<n>` in the command sent to remote Gateways).

### 3. Use

Every object reads the system value with `getSystemMinReadyForEventGenerationStartIteration()`. Call it M.

| Start step | Who acts |
|---|---|
| 0 | DTC front-ends: SoftReset, start ROCs. |
| 1 | ARTDAQSupervisors start artdaq (fixed step number in the core code). |
| M - 1 | DTC front-ends: final SoftReset. CFO front-end: SoftReset. |
| M | CFO front-end launches the run plan: events start. |

The CFO refuses to start if M is less than 2.

## Stop

Stop is the mirror of Start, with one difference: the CFO does not declare a step of its own. It uses the system
value.

### 1. Declare

Any state machine object can override

```cpp
unsigned int getMaxReadyForEventGenerationStopIteration(void) const override;
```

It returns the Stop step by which this object is ready for event generation to stop. The default is 0, which
means "events may stop right away". An object that needs events to keep coming during its first Stop steps
(for example to finish a readout) returns a larger number.

| Object | Returns |
|---|---|
| CFO front-end | not overridden (0) |
| DTC front-end | the largest of its ROCs' values (0 if none) |
| ROC | 0 unless overridden |

### 2. Collect

Before the Gateway sends Stop, it asks everybody and keeps the largest value:

- local supervisors: SOAP `MaxReadyForEventGenerationStopIterationRequest`, reply parameter `MaxIteration`;
- remote subsystem Gateways: UDP `GetMaxEventGenStopIteration`.

The result goes out with the Stop message (SOAP parameter `MaxReadyForEventGenerationStopIteration`, and
`MaxReadyForEventGenerationStopIteration:<n>` in the command sent to remote Gateways). The Gateway log shows
`MaxReadyForEventGenerationStopIteration ceiling = <n>`.

### 3. Use

Every object reads the system value with `getSystemMaxReadyForEventGenerationStopIteration()`
(in a supervisor: `RunControlStateMachine::getMaxReadyForEventGenerationStopIteration()`). Call it S.

| Who | Stops at step | Where it is set |
|---|---|---|
| CFO front-end | S | `CFOFrontEndInterface::stop()` |
| DTC front-end | S + 1 | `STOP_SUBSYSTEM_ITERATION_OFFSET_DTC` in `CFOandDTCCoreVInterface.h` |
| STM DAQ supervisor | S + 1 | `STOP_SUBSYSTEM_ITERATION_OFFSET_STM_DAQ` in `STMDAQSupervisor.h` (otsdaq-mu2e-stm) |
| ARTDAQSupervisor | S + 1 + `OTS_ARTDAQ_STOP_ITERATION_OFFSET` | `ARTDAQSupervisor::transitionStopping()` (core otsdaq) |

A DTC in hardware development mode generates the events itself (CFO emulation), so it stops at S, not S + 1.

### The environment variable

The ARTDAQSupervisor is core otsdaq code and knows nothing about DTCs. It stops artdaq one step after event
generation stops, plus an offset the experiment chooses:

```
OTS_ARTDAQ_STOP_ITERATION_OFFSET   (unsigned integer; 0 if not defined)
```

**Mu2e needs the value 1**, so that the DTCs and the STM DAQ (S + 1) stop before artdaq (S + 2). The variable must be set in the
environment of every process that runs an ARTDAQSupervisor. If it is not set, the DTCs and artdaq stop in the same
step and their order is not defined. A value that is not a number makes Stop fail with an error that names the
variable.

## How to add a requirement

- "My object must finish something before events start": override
  `getMinReadyForEventGenerationStartIteration()` and do the work in `start()` at the steps before the value you return.
- "My object needs events to keep coming for the first N Stop steps": override
  `getMaxReadyForEventGenerationStopIteration()` to return N and do the work in `stop()` at steps 0 to N - 1.
  A ROC's value reaches the Gateway through its DTC.
- "My object must stop after the CFO but is not a DTC": wait in `stop()` until step
  `getSystemMaxReadyForEventGenerationStopIteration() + 1`.

## Not done yet

- `OTS_ARTDAQ_STOP_ITERATION_OFFSET=1` is set in `otsdaq-mu2e-config/hwdev_spack_fast_setup_ots.sh` only (the
  script `setup_ots.sh` points to in the development area). The other setup scripts in otsdaq-mu2e-config do not set it yet.
