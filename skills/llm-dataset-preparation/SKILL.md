---
name: llm-dataset-preparation
description: Prepare and audit datasets for LLM supervised fine-tuning, continued pretraining and preference learning, including conversation schemas, leakage-resistant splits, chat templates, loss masks and token budgets.
---

# LLM dataset preparation

Produce a versioned training artifact and a data-quality report, not just a JSONL conversion. Establish the intended behavior, source rights, task/language mix, model tokenizer/template and evaluation unit. Preserve raw inputs separately from derived examples; record every exclusion and transformation with source IDs.

Choose the objective before the schema: document text for continued pretraining; high-quality demonstrations for SFT; matched prompt/chosen/rejected pairs for preference training. Do not turn arbitrary transcripts or model-generated answers into verified targets without review.

Split by the actual evaluation unit (entity, conversation or time), then check exact and near duplicates across splits. Record licenses, provenance, mixture weights and synthetic-data status. Validate schema, tokenizer/chat template, EOS/padding, label masks, packing and length budgets against the actual trainer. Use the project's existing audit tooling for bounded structural/overlap checks with line references; no audit script is bundled. A structural pass does not establish privacy, label correctness or absence of paraphrase leakage.

Before a large run, inspect the trainer's actual post-collation batch: decode inputs and supervised labels separately, count non-ignored labels and verify EOS treatment. Preserve the test split while choosing filters/hyperparameters on train/validation. Verify adapter/export behavior with the selected trainer; for notebook execution use [Google Colab training](../google-colab-training/SKILL.md).

Deliver schema and source revisions, split/group policy, quality/overlap counts, tokenizer/template fingerprints, length and supervised-token statistics, excluded-row reasons and an example batch inspection. A structural pass is only one part of readiness.

> PocketHarness note: this skill's bundled code assets were removed (the harness ships only native C/C++ and bash). Write the equivalent in the project's own language when needed, and prefer `pocket kit` (wav, audio, spring, svg, shot, web) where it covers the job.
