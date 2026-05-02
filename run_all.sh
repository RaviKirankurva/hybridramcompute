#!/bin/bash

# Define modes and precisions
modes=("local" "cxl" "hybrid")
precisions=("FP32" "FP16" "INT8")

# Clean and rebuild the project
make clean && make -j

# Create base directory to store results
mkdir -p results

# Loop through each mode and precision combination
for m in "${modes[@]}"
do
  for p in "${precisions[@]}"
  do
    # Create directory for each mode and precision combination
    result_dir="results/$m/$p"
    mkdir -p "$result_dir"

    echo "===================================="
    echo "Running: MODE=$m  PRECISION=$p"
    echo "===================================="

    # Run the simulation, storing results in the respective folder
    echo -e "$m\n$p" | ./ramulator \
      configs/TLDRAM-config.cfg \
      --mode=cpu \
      --stats "$result_dir/out_${m}_${p}_$(date +%Y%m%d_%H%M%S).txt" \
      traces/kv_cache.trace
  done
done

echo "✅ ALL 9 RUNS COMPLETED"
