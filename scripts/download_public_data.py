from pathlib import Path
import urllib.request
import zipfile

URL = "https://data.binance.vision/data/spot/daily/aggTrades/BTCUSDT/BTCUSDT-aggTrades-2024-01-10.zip"
DATA_DIR = Path(__file__).resolve().parents[1] / "data"
ZIP_PATH = DATA_DIR / "BTCUSDT-aggTrades-2024-01-10.zip"
CSV_PATH = DATA_DIR / "BTCUSDT-aggTrades-2024-01-10.csv"

def main() -> None:
    DATA_DIR.mkdir(parents=True, exist_ok=True)
    if CSV_PATH.exists():
        print(f"Already exists: {CSV_PATH} ({CSV_PATH.stat().st_size / 1e6:.1f} MB)")
        return

    print(f"Downloading {URL} -> {ZIP_PATH} ...")
    urllib.request.urlretrieve(URL, ZIP_PATH)
    print(f"Downloaded {ZIP_PATH.stat().st_size / 1e6:.1f} MB. Extracting...")
    with zipfile.ZipFile(ZIP_PATH, "r") as zf:
        zf.extractall(DATA_DIR)
    ZIP_PATH.unlink(missing_ok=True)
    print(f"Ready: {CSV_PATH} ({CSV_PATH.stat().st_size / 1e6:.1f} MB)")

if __name__ == "__main__":
    main()
