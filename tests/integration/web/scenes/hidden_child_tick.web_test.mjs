export async function run({ page }) {
  let heard = new Set();
  page.on("console", (msg) => { if (msg.text().startsWith("tick ")) heard.add(msg.text().slice(5)); });
  const phase = async (what, want) => {
    heard = new Set();
    await page.waitForTimeout(300);
    const got = [...heard].sort().join(",");
    if (got !== want) throw new Error(`${what}: ticked [${got}], want [${want}]`);
  };
  await phase("closed", "closed");
  await page.locator(".toggle").click();
  await phase("open", "nested");
  await page.locator(".flip").click();
  await phase("inner hidden", "");
  await page.locator(".toggle").click();
  await phase("closed again", "closed");
}
