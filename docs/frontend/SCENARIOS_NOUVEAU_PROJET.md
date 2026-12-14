# Parcours « nouveau projet » — scénarios à vérifier

## Objectif

Vérifier qu'un utilisateur peut créer un projet, importer six tuiles dans une grille 3 × 2, régler les paramètres, lancer l'assemblage réel et exporter le résultat.

## Préparation

Créer un dossier contenant exactement six TIFF lisibles. Les noms peuvent être
libres : leur position est définie dans la grille de l'interface.

- `tuile-01.tif`, `tuile-02.tif` ;
- `tuile-03.tif`, `tuile-04.tif` ;
- `tuile-05.tif`, `tuile-06.tif`.

## Scénario nominal

1. Sur l'accueil existant, cliquer sur **+ Nouveau projet…** et saisir un nom.
2. Dans l'onglet **Grille**, importer le dossier des tuiles. Vérifier les valeurs par défaut : grille 3 × 2 et recouvrements horizontal et vertical de 20 %.
3. Réorganiser les tuiles par glisser-déposer si nécessaire.
4. Vérifier que les six noms sont affichés à la bonne ligne et à la bonne colonne.
5. Pour le parcours nominal, lancer l'assemblage.
6. Variante de vérification JSON sans exécuter le pipeline : cliquer sur **Valider la grille** dans l'onglet **Grille**. Dans le message **Grille validée**, relever le chemin affiché après « JSON backend généré : ».
7. Pour cette variante, ouvrir le fichier à ce chemin et vérifier : `project.inputDirectory`, `project.cacheDirectory`, `project.grid.rows = 3`, `project.grid.columns = 2`, le recouvrement `0.2`, les steps `overlap-estimation`, `phase-correlation`, `absolute-pos`, `intensity-correction`, `graphcut`, `fusion`, `export` et `run.checkpointDirectory`. Le script est écrit dans `setup.cacheDirectory` (`<Documents>/Polyptik/.cache/<clé>`). Dans le step `import`, le paramètre `tiles` liste les six tuiles : pour chacune, son fichier et sa case (`row`, `column`), telles qu'elles sont placées dans la grille. Il n'y a pas d'`id` : `import` le calcule (0 à 5, ligne par ligne).

Résultat attendu : le backend est exécuté dans un `QThread` dédié (`PipelineRunnerClass` / `PipelineWorkerClass`), les étapes s'affichent au fil du calcul et l'utilisateur peut exporter la mosaïque (dossier de sortie choisi au moment de l'export).

## Scénarios d'erreur

### Tuile dupliquée

Importer deux fois le même chemin ou affecter la même image à deux cases.

Résultat attendu : la génération est bloquée et le doublon est nommé.

### Fichier supprimé après import

Importer les tuiles, supprimer l'un des fichiers, puis générer.

Résultat attendu : la génération est bloquée et le chemin absent est affiché.

### Grille incohérente

Passer la grille à 2 × 2 en conservant six fichiers, ou à 3 × 2 avec seulement cinq fichiers.

Résultat attendu : la génération est bloquée avec le nombre de cases et de tuiles attendu/trouvé.

### Dossier d'entrée invalide

Déplacer ou supprimer le dossier d'entrée après l'import, puis lancer.

Résultat attendu : le calcul est bloqué et le dossier ou fichier absent est indiqué.
