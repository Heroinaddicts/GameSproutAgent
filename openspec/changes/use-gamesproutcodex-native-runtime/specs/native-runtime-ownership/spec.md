## Purpose

原生线程从发起、恢复到验收均可追溯。项目业务只保存验收需要的额外事实，用户可以继续任务而不会导致重复执行或重复收费。

## ADDED Requirements

### Requirement: Native execution authority
The host SHALL bind permissions to the task and deduplicate evidence by the complete execution identity.

#### Scenario: Restricted verification
- **WHEN** a user requests existing tests without edits and a role resumes the task
- **THEN** the role can run supported isolated checks but cannot change project sources

#### Scenario: Reused item identifier
- **WHEN** a later turn reports failure using the same item identifier as a previously successful check
- **THEN** the previous success no longer satisfies that check and duplicate notifications do not change the outcome

### Requirement: Recoverable history
The client SHALL use native history pages to recover conversation turns independently of a decision to submit work.

#### Scenario: Uncertain completion
- **WHEN** the currently loaded page lacks a conclusive receipt
- **THEN** no automatic resubmission or acceptance occurs based on that absence

### Requirement: Scoped evidence and model use
The host SHALL constrain evidence to the current revision and workspace, and prevent duplicate paid corrections within one turn.

#### Scenario: Stale evidence
- **WHEN** references no longer match the revision or the corresponding receipt
- **THEN** the evidence cannot satisfy a task requirement

#### Scenario: Expired correction
- **WHEN** a consumed correction is older than the pending receipt expiry
- **THEN** no additional correction is granted for that turn

#### Scenario: Experimental native features
- **WHEN** project isolation or cost attribution cannot be demonstrated for a capability
- **THEN** the application keeps the capability disabled and uses one execution owner
