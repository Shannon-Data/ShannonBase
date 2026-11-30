For Machine Learing Libs. We will incorporate some ML libs for query optimization in MySQL.
(https://github.com/microsoft/LightGBM)

1) to build a static libs, using this command to compile LightGBM (with the latest version if needed):
cmake .. -DBUILD_STATIC_LIB=ON  -DUSE_MPI=OFF -DUSE_OPENMP=OFF -DCMAKE_INSTALL_PREFIX=../install -DCMAKE_BUILD_TYPE=Release

Now, compiling with mysql cmake.

Model compatibility

Models trained with the corrected reader store the selected feature order and
the final text dictionaries. Classifiers also store class_labels, in output
index order. Keep this metadata together with the model when exporting or
importing it.

Retrain older models that used categorical features, feature selection, or
continuous targets before relying on their predictions or scores. Existing
weights cannot be corrected by changing metadata. Classifiers without
class_labels can still predict. Table evaluation requires the original class
mapping or a retrained model.

Forecasting training currently fits a regression over table features.
Chronological evaluation, MASE, and future-horizon prediction are unsupported.
Recommendation ranking metrics report an unsupported error.

Topic modeling uses corpus TF-IDF to learn weights for words and adjacent
two-word phrases in a CHAR, VARCHAR, or TEXT column. Train with task
topic_modeling, document_column, and a NULL target. Load the resulting model
and use ML_PREDICT_TABLE to write tags to ml_results.predictions.tags. The
topk option limits tags per document and defaults to 10. NULL documents and
documents without known terms yield an empty tag array. ML_SCORE and
ML_EXPLAIN routines are unsupported for this task.

Topic training and inference accept up to 64 KiB per document after UTF-8
conversion. Training accepts up to 64 MiB of text and 50,000 distinct terms.

Local ONNX session limits apply per process: four generators (including
sessions being loaded), four embedding models, and two concurrent PII
sessions. An idle session may be evicted to load a different model. The
generator also caps its per-request KV buffer allocation at 2 GiB. Model weights and other
server allocations fall outside these limits.
