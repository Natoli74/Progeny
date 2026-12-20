# Reproducing the benchmark environment on Google Compute Engine

Everything here runs from Cloud Shell or any machine with `gcloud`.
Replace `<PROJECT_ID>` with your own project.

## 1. Project, budget, API

1. Create a project and link a billing account.
2. Billing → Budgets & caps → Create: alerts only, a monthly amount, alerts
   at 50/90/100%. Uncheck "Other savings" if you are on free-trial credit,
   or the credits hide all spend from the budget.
3. Enable Compute Engine:

```bash
gcloud config set project <PROJECT_ID>
gcloud services enable compute.googleapis.com
```

## 2. VM

```bash
gcloud compute instances create progeny-dev --zone=us-central1-a \
  --machine-type=n2-standard-8 \
  --image-family=ubuntu-2404-lts-amd64 --image-project=ubuntu-os-cloud \
  --boot-disk-size=50GB --boot-disk-type=pd-balanced \
  --no-shielded-secure-boot --shielded-vtpm --shielded-integrity-monitoring
```

- `--no-shielded-secure-boot`: Secure Boot refuses unsigned modules.
- n2-standard-8 for benchmarks (contention only shows with several CPUs);
  n2-standard-4 is enough for development. Change size with
  `instances stop`, `instances set-machine-type`, `instances start`.
- Free-trial accounts are limited to 8 vCPUs at once.

## 3. Toolchain

```bash
gcloud compute ssh progeny-dev --zone=us-central1-a --command='
  sudo apt-get update -qq &&
  sudo DEBIAN_FRONTEND=noninteractive apt-get install -y -qq \
    build-essential linux-headers-$(uname -r) git cmake python3 &&
  printf "kernel.panic = 10\nkernel.panic_on_oops = 1\n" | sudo tee /etc/sysctl.d/90-progeny.conf &&
  sudo sysctl --system >/dev/null &&
  cat /sys/kernel/security/lockdown &&
  git clone https://github.com/Natoli74/Progeny.git'
```

`lockdown` must show `[none]`. The two sysctls make a kernel bug reboot the
VM after 10 seconds instead of leaving it half-working.

## 4. Run

```bash
gcloud compute ssh progeny-dev --zone=us-central1-a \
  --command='cd Progeny && sudo bash bench/run_all.sh 2>&1 | tee run_all.log'
```

About 30 minutes on 8 vCPUs. Results land in `results/<time>-<host>-<cpus>-*/`
with an `env.txt` recording the commit, kernel, CPU and machine type.

## 5. Notes on measurement

- Conditions are interleaved within each repetition, so VM drift affects
  them equally. Compare numbers within one run: a restarted VM can land on
  a different physical host and shift absolute numbers.
- Treat differences under about 3% as noise; p99 is noisier than p50.
- Stop the VM when idle: `gcloud compute instances stop progeny-dev --zone=us-central1-a`.
