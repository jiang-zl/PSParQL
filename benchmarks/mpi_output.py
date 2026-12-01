"""Read the master rank's stream from MPICH Hydra's -l output."""
import re


def rank_zero_output(text):
    # Hydra can prefix each write, even in the middle of a number or a line.
    # Concatenate only rank 0's payloads; removing every label would also
    # splice other workers' output into a split answer or metrics record.
    chunks = re.split(r"\[(\d+)\][ \t]", text)
    if len(chunks) == 1:
        return text
    return "".join(body for rank, body in zip(chunks[1::2], chunks[2::2]) if rank == "0")
