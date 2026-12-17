# Polyptik : guide utilisateur

Ce guide explique comment préparer des tuiles photographiques, les assembler et enregistrer le résultat. Pour retrouver ce guide dans Polyptik, ouvrez **Aide > Guide utilisateur…** et cliquez sur une rubrique du sommaire.

> Les textes des boutons cités ci-dessous sont ceux de l'interface en français. Ils peuvent légèrement varier d'une version à l'autre.

## Sommaire

1. [Avant de commencer](#avant-de-commencer)
2. [Lancer l'application et comprendre l'écran](#lancer-lapplication-et-comprendre-lécran)
3. [Créer ou ouvrir un projet](#créer-ou-ouvrir-un-projet)
4. [Importer et organiser les tuiles](#importer-et-organiser-les-tuiles)
5. [Régler la chaîne d'assemblage](#régler-la-chaîne-dassemblage)
6. [Lancer le calcul](#lancer-le-calcul)
7. [Contrôler et corriger l'alignement](#contrôler-et-corriger-lalignement)
8. [Examiner les lignes de couture](#examiner-les-lignes-de-couture)
9. [Examiner, recadrer et exporter l'image finale](#examiner-recadrer-et-exporter-limage-finale)
10. [Enregistrer, rouvrir et annuler des actions](#enregistrer-rouvrir-et-annuler-des-actions)
11. [Comprendre le journal et le cache](#comprendre-le-journal-et-le-cache)
12. [Résoudre les problèmes courants](#résoudre-les-problèmes-courants)
13. [Liste de contrôle rapide](#liste-de-contrôle-rapide)

## Avant de commencer

### Ce qu'il vous faut

- L'application Polyptik fournie ou installée par votre organisation.
- Les fichiers image source des tuiles, au format TIFF (`.tif` ou `.tiff`).
- Un dossier de destination où vous avez le droit d'enregistrer les fichiers du projet et l'image assemblée.
- Suffisamment d'espace libre sur le disque : les photos haute résolution et le résultat assemblé peuvent être volumineux.

Gardez les TIFF source dans un dossier stable. Une fois importés, ne les déplacez pas, ne les renommez pas et ne les supprimez pas : le projet doit pouvoir retrouver les fichiers à leur emplacement d'origine. Le calcul ne remplace pas vos images source.

### Lancer l'application

Si l'application est installée, lancez-la avec son raccourci dans le menu Démarrer ou sur le Bureau. Si l'on vous a remis un dossier d'application prêt à l'emploi, utilisez les instructions de la personne qui vous l'a fourni.

Si vous ne trouvez ni raccourci ni application, demandez de l'aide à votre administrateur ou à votre support informatique.

### Vocabulaire

- **Tuile** : une photographie parmi les images qui composent une mosaïque.
- **Grille** : le tableau de cases indiquant la position de chaque tuile, en lignes et en colonnes.
- **Recouvrement** : la zone photographiée deux fois entre deux tuiles voisines.
- **Alignement** : le placement des tuiles les unes par rapport aux autres.
- **Ligne de couture** : la limite choisie par le logiciel entre deux tuiles assemblées.
- **Cache** : des fichiers de travail calculés par l'application. Ce ne sont ni vos photos source ni votre export final.

## Lancer l'application et comprendre l'écran

Au démarrage, l'application affiche l'accueil avec les boutons **+ Nouveau projet…** et **Importer un projet…**, ainsi que les projets récents.

Dans un projet, l'écran est organisé en plusieurs zones :

- **Tout en haut** : la barre de menus (**Fichier**, **Édition**, **Affichage**, **Assemblage**, **Aide**).
- **Sous la barre de menus** : les modes de travail, les commandes de calcul et le bouton **Paramètres**.
- **Au centre** : la grille ou l'image affichée.
- **À droite** : le panneau latéral. Son contenu change selon le mode sélectionné.
- **À gauche de l'image**, lorsqu'une barre d'outils est affichée : les outils de déplacement, de zoom, de sélection, de point, de mesure et, dans l'image finale, de recadrage.
- **Sous l'image**, les boutons **−** et **+** permettent de régler le zoom. Le pourcentage indique le niveau actuel.
- **Le Journal** : les informations, avertissements et erreurs produits pendant le travail.

Les cinq modes disponibles sont **Projet**, **Tuiles**, **Alignement**, **Ligne de couture** et **Image finale**. Certains modes ne deviennent accessibles qu'après le calcul de l'étape nécessaire.

Pour afficher ou masquer le panneau latéral, cliquez sur le bouton **Paramètres** sous la barre de menus, choisissez **Affichage > Panneaux > Panneau latéral** dans la barre de menus, ou appuyez sur **Tab**. Les onglets du panneau droit changent selon le mode. En mode **Alignement**, ouvrez l'onglet **Affichage** et cliquez sur **Vue d'ensemble** pour revenir à l'ensemble des tuiles.

Raccourcis utiles :

| Action | Raccourci |
|---|---|
| Importer un dossier de tuiles | `Ctrl+I` |
| Enregistrer le projet | `Ctrl+S` |
| Exporter l'image ou le rapport | `Ctrl+E` |
| Tout lancer | `F5` |
| Afficher ou masquer le panneau latéral | `Tab` |

Les commandes **Annuler** et **Rétablir**, lorsqu'elles sont disponibles, se trouvent dans le menu **Édition** de la barre tout en haut. Le guide est accessible depuis **Aide > Guide utilisateur** dans cette même barre.

## Créer ou ouvrir un projet

### Créer un nouveau projet

1. À l'accueil, cliquez sur **+ Nouveau projet…**.
2. Saisissez un nom facile à reconnaître, par exemple `Eglise_Nef_2025`, puis confirmez.
3. Un projet vide s'ouvre. L'importation des tuiles se fait ensuite dans le mode **Tuiles**.
4. Enregistrez le projet avec **Ctrl+S**. Lors du premier enregistrement, choisissez un dossier facile à retrouver et conservez le nom proposé avec l'extension `.projPolyptik`.
5. Laissez les TIFF source dans leur dossier d'origine ; le fichier `.projPolyptik` ne contient pas une nouvelle copie de vos photographies.

Enregistrez régulièrement, surtout après avoir modifié la grille ou les paramètres d'assemblage.

### Ouvrir un projet existant

1. À l'accueil, cliquez sur **Importer un projet…**, ou utilisez **Fichier > Ouvrir un projet…**.
2. Sélectionnez votre fichier `.projPolyptik` ou `.json`. Pour ouvrir un ancien projet `.kikproj`, choisissez **Tous les fichiers** dans la liste des formats.
3. L'écran suivant résume l'état des résultats enregistrés.
4. Choisissez :
   - **Ouvrir** pour ouvrir le projet sans reprendre automatiquement un calcul interrompu.
   - **Ouvrir et reprendre** lorsque le bouton est disponible et que vous souhaitez poursuivre le calcul à partir des résultats de reprise trouvés.
   - **Annuler** pour revenir sans ouvrir le projet.

Si l'application indique que des images sont absentes, les fichiers source ont peut-être été déplacés ou renommés. Replacez-les à leur emplacement d'origine ou demandez de l'aide avant de poursuivre.

## Importer et organiser les tuiles

1. Sélectionnez le mode **Tuiles**.
2. Dans le panneau droit, ouvrez l'onglet **Grille** si nécessaire.
3. Cliquez sur **Importer un dossier de tuiles…**. Vous pouvez aussi utiliser `Ctrl+I`.
4. Choisissez le dossier qui contient les fichiers TIFF à assembler.
5. Vérifiez la grille affichée au centre : chaque case doit contenir la tuile attendue.

Seuls les fichiers TIFF sont acceptés comme tuiles. Lors du premier import dans une grille vide, les fichiers peuvent être placés automatiquement à partir de leurs noms. Pour un placement explicite par coordonnées, terminez le nom de chaque fichier par `_C<colonne>_R<ligne>` avant l'extension. Les coordonnées commencent à zéro :

```text
mur_C00_R00.tif   première colonne, première ligne
mur_C01_R00.tif   deuxième colonne, première ligne
mur_C00_R01.tif   première colonne, deuxième ligne
```

Le nom doit se terminer par ces coordonnées (à part l'extension). Les numéros `C` indiquent les colonnes et les numéros `R` les lignes. Si les noms ne suivent pas ce modèle, ou si des coordonnées sont répétées, vérifiez et corrigez le placement dans la grille.

### Régler la taille et la prise de vue

Dans le panneau **Grille** :

- **Lignes** et **Colonnes** définissent le nombre de cases. Les valeurs sont comprises entre 1 et 20.
- Après un changement de dimensions, vérifiez l'ordre des tuiles. Polyptik peut réutiliser les coordonnées des noms de fichiers si elles sont valides et uniques. Après un échange manuel ou un décalage des tuiles, la disposition personnalisée est prioritaire.
- Sélectionnez une case et cliquez sur **Ajouter tuile…** pour y placer ou remplacer un TIFF.
- Pour retirer une tuile sans supprimer le fichier source, faites un clic droit sur la tuile et choisissez une action.
  - **Supprimer et décaler les suivantes** décale les cases suivantes dans l'ordre de prise de vue, y compris les cases vides. Les lignes vides en fin de grille peuvent disparaître. Le bouton **Supprimer tuile** et la touche **Suppr** ont le même effet.
  - **Retirer de la case (laisser vide)** laisse les autres tuiles en place. Remplissez la case avant de lancer le calcul.
- Vérifiez la confirmation avant de retirer la tuile. Les corrections manuelles des paires seront effacées. En cas d'erreur, utilisez immédiatement **Édition > Annuler**.
- La grille doit contenir une tuile dans chaque case avant le calcul.

Dans le groupe **Prise de vue** :

- **Recouvrement horizontal** et **Recouvrement vertical** indiquent quelle part des images voisines a été photographiée en commun. Entrez les valeurs connues si vous les avez.
- **Lier les deux valeurs** conserve le même pourcentage horizontal et vertical.
- **Afficher les paramètres avancés** permet de régler la marge d'incertitude. Pour un premier essai, gardez le réglage automatique si vous ne savez pas quelle valeur choisir.

### Vérifier la grille

1. Vérifiez que le nombre de lignes et de colonnes correspond à votre prise de vue.
2. Vérifiez visuellement que chaque tuile se trouve dans la bonne case.
3. Cliquez sur **Valider la grille**. L'application contrôle les fichiers et les réglages, puis signale les problèmes à corriger.
4. La validation est également faite automatiquement lorsque vous lancez le calcul.

Si vous disposez d'une vue complète de l'œuvre, cliquez sur **Importer une image de référence…**. Vous pourrez la superposer à la mosaïque dans **Image finale**.

## Régler la chaîne d'assemblage

Cliquez sur **Paramètres**, sous la barre de menus, pour afficher le panneau droit. Ouvrez-y l'onglet **Chaîne** : ses listes déroulantes déterminent les méthodes utilisées par le calcul. Pour modifier un choix, ouvrez la liste correspondante et sélectionnez une valeur.

| Réglage | Choix affichés | Explication et point de départ conseillé |
|---|---|---|
| **Recouvrement** | **Réglage de la grille** ou **Mesuré** | **Réglage de la grille** reprend les pourcentages saisis dans l'onglet **Grille** : choisissez-le si ces valeurs décrivent bien la prise de vue. **Mesuré** demande au logiciel d'estimer le recouvrement dans les images ; essayez-le si vous ne connaissez pas précisément les valeurs ou si le recouvrement réel diffère des valeurs prévues. |
| **Appariement** | **Corrélation de phase**, **SIFT** ou **LightGlue** | **Corrélation de phase** est un premier choix lorsque deux tuiles voisines ont une zone commune suffisamment reconnaissable et qu'un simple décalage entre elles est attendu. **SIFT** recherche des détails locaux distinctifs ; essayez-le si la corrélation de phase ne donne pas un alignement convaincant et que les images contiennent des détails repérables. **LightGlue** est une autre méthode de recherche de correspondances, fondée sur un modèle appris ; essayez-la si SIFT ne fournit pas de correspondances satisfaisantes. Elle nécessite que le modèle soit installé et peut être plus exigeante en calcul. |
| **Égalisation** | **Gains et éclairage** ou **Gains seuls** | Les deux méthodes corrigent les différences de luminosité entre les tuiles. **Gains seuls** applique une correction de luminosité par tuile ; **Gains et éclairage** ajoute une correction progressive de l'éclairage dans l'image. Si des variations d'éclairage sont visibles à l'intérieur des tuiles, essayez cette deuxième option. |
| **Couture** | **Coupe de graphe** ou **Programmation dynamique** | Choisit comment sont calculées les limites entre les images assemblées. Commencez par la méthode déjà sélectionnée ; si les limites sont visibles ou passent à un endroit gênant, comparez le résultat avec l'autre méthode. |
| **Vérification** | **Aucune** ou **Contrôle qualité** | Activez **Contrôle qualité** si vous souhaitez que le calcul examine notamment la couverture, le positionnement, les coutures et la saturation. |

Le **Vote 2D** n'est pas un choix supplémentaire dans les menus : il est appliqué automatiquement après **SIFT** ou **LightGlue**. Ces méthodes produisent plusieurs correspondances de points entre deux tuiles ; certaines peuvent être erronées. Le Vote 2D repère le groupe de points qui indique un déplacement cohérent et écarte les correspondances qui s'en éloignent. Il peut aussi signaler des motifs répétitifs ambigus au lieu de choisir silencieusement le mauvais déplacement. La corrélation de phase estime directement un déplacement global et ne passe pas par cette étape de filtrage des correspondances.

Ces conseils sont des points de départ, pas une garantie qu'une méthode conviendra à toutes les images. Comparez les résultats dans les vues **Alignement** et **Ligne de couture**. Les options de la chaîne sont visibles dans le panneau droit, onglet **Chaîne** ; elles ne se trouvent pas dans le menu **Assemblage** en haut de la fenêtre.

Les réglages existants sont un point de départ. Si vous ne savez pas quelle méthode choisir, conservez-les et faites d'abord un calcul. Changer une méthode après le calcul peut rendre les résultats précédents obsolètes : relancez alors le calcul pour obtenir une image correspondant aux nouveaux choix.

L'onglet **Chaîne** affiche également les étapes du traitement. Pour reprendre à partir d'une étape, sélectionnez-la puis cliquez sur **Relancer à partir d'ici**. Un double-clic sur une étape lance aussi cette action. Si vous ne savez pas quelle étape reprendre, utilisez plutôt **Tout lancer**.

## Lancer le calcul

1. Enregistrez le projet avec `Ctrl+S`.
2. Vérifiez que les tuiles et les réglages sont corrects.
3. Cliquez sur **Tout lancer** ou appuyez sur `F5`.
4. Suivez l'avancement dans la barre de progression et dans le **Journal**.

Le lancement valide la grille automatiquement. Après un import, l'application peut d'abord préparer les aperçus des tuiles en arrière-plan. Le bouton peut alors afficher **En attente…**. Laissez cette préparation se terminer ; le calcul démarrera ensuite. La première exécution peut prendre du temps sur de grandes images.

Pendant le calcul :

- Cliquez sur **Pause** pour mettre le traitement en pause ; cliquez sur **Reprendre** pour le poursuivre.
- Cliquez sur **Arrêter** si vous devez interrompre le calcul. Une interruption peut laisser certaines étapes inachevées ; vous pourrez rouvrir le projet et reprendre si les résultats disponibles le permettent.
- Évitez de fermer l'application ou d'éteindre l'ordinateur pendant l'écriture des résultats.

À mesure que les étapes aboutissent, les modes **Alignement**, **Ligne de couture** et **Image finale** deviennent disponibles. Si une étape échoue, lisez le message d'erreur dans le Journal avant de relancer.

Si l'estimation du recouvrement échoue, vérifiez d'abord l'ordre des tuiles et les pourcentages de la grille. Si la fenêtre propose **Continuer quand même**, Polyptik conserve les recouvrements mesurés et utilise les valeurs de la grille pour rechercher des correspondances sur les paires restantes. Vérifiez ces paires dans **Alignement** avant d'exporter. Une mauvaise estimation peut entraîner un décalage.

## Contrôler et corriger l'alignement

1. Après le calcul, passez au mode **Alignement**.
2. Dans le panneau droit, ouvrez l'onglet **Paire**.
3. Consultez la liste des paires de tuiles et leur état. Le résumé indique le nombre de paires fiables et le nombre de paires à vérifier.
4. Cochez **À vérifier seulement** pour limiter la liste aux paires de tuiles qui demandent votre attention.
5. Cliquez sur **Suivante à vérifier** pour passer à la prochaine paire de tuiles concernée.
6. Sélectionnez une paire de tuiles pour examiner les deux images et les informations associées.

Si une paire de tuiles semble correctement alignée, vous pouvez la laisser telle quelle. Si l'interface propose **Valider** pour une paire de tuiles signalée, utilisez ce bouton seulement après avoir vérifié visuellement son placement.

### Corriger une paire avec des points

Lorsque les deux images de la paire sont disponibles :

1. Sélectionnez la paire de tuiles, puis cliquez sur **Corriger**.
2. Dans la tuile A, cliquez sur un détail reconnaissable (par exemple un coin, une tache ou une marque).
3. Dans la tuile B, cliquez sur le même détail.
4. Continuez à ajouter des couples de points si nécessaire. Chaque point de A doit être suivi du point correspondant dans B.
5. Cliquez sur **Terminer** pour finir la saisie des points correspondants.

Si la case **Recalage automatique du clic** est disponible et cochée, Polyptik cherche à affiner le point B près du clic. Vérifiez sa position sur le même détail que dans A. Si le recalage est incertain ou indisponible, le clic initial est conservé. Décochez cette option pour placer le point vous-même.

Pour supprimer une paire de points, sélectionnez-la dans la liste et cliquez sur **Retirer** suivi de son numéro, ou appuyez sur **Suppr** dans l'image. Un clic droit sur un point en attente permet de le retirer. **Annuler** abandonne les modifications faites sur la paire de tuiles pendant cette session de saisie. Si vous avez corrigé une paire de tuiles, le bouton **Appliquer et recalculer** ou **Recalculer** relance le traitement pour mettre à jour les positions et l'image finale. Les corrections manuelles ne sont pas appliquées à l'image finale tant que ce recalcul n'a pas été effectué.

Si les images nécessaires à la correction par points ne sont pas disponibles, l'application peut proposer une fenêtre de réglage manuel du décalage. Suivez les indications affichées dans cette fenêtre.

## Examiner les lignes de couture

1. Sélectionnez le mode **Ligne de couture** après le calcul.
2. Dans le panneau de droite, ouvrez l'onglet **Affichage**.
3. Utilisez les boutons **Provenance des tuiles** et **Ligne de couture** pour afficher ou masquer :
   - la **provenance des tuiles**, qui colore les zones selon l'image dont elles proviennent ;
   - les **lignes de couture**, qui montrent les limites retenues entre les tuiles.

Ces commandes modifient uniquement l'affichage.

Dans une zone commune à deux tuiles, Polyptik favorise les détails les plus nets pour déterminer quelle tuile conserver. Zoomez sur les contours fins ou les motifs répétitifs et alternez entre la provenance et l'image pour vérifier que les détails restent continus le long de la couture.

## Examiner, recadrer et exporter l'image finale

### Examiner l'image

1. Sélectionnez **Image finale**.
2. Utilisez les boutons **−** et **+** pour changer le zoom. Le pourcentage se trouve à côté de ces boutons.
3. Utilisez la commande d'ajustement à la fenêtre pour voir toute l'image, ou la commande 100 % pour examiner les pixels à leur taille réelle.
4. Dans le panneau droit, l'onglet **Calques** permet de choisir les calques ou masques affichés. L'onglet **Vérification** présente les contrôles de qualité lorsqu'ils ont été calculés.

Dans la barre d'outils à gauche, l'outil **Main (H)** sert à déplacer la vue. Les outils **Zoom (Z)**, **Sélection (V)**, **Point (P)** et **Mesure (I)** sont également accessibles selon le mode.
### Caler l'image de référence

1. Dans **Calques**, cochez **Image de référence**. Elle apparaît par transparence, ajustée au cadre de la mosaïque.
2. Si elle n'a pas la même taille que l'œuvre assemblée, réglez **Échelle de la référence** avec les flèches ou en tapant une valeur : 100 % correspond à la taille ajustée. Les proportions sont conservées.
3. Cochez **Déplacer la référence**. En dehors du mode de recadrage, maintenez le bouton gauche de la souris enfoncé et faites glisser la référence jusqu'à aligner un détail reconnaissable avec la mosaïque. Le bouton central déplace la vue entière.
4. Vérifiez l'alignement sur un deuxième détail éloigné. S'il est décalé, corrigez l'échelle, puis la position. Décochez ensuite **Déplacer la référence**. **Recentrer la référence** rétablit sa position initiale, sans changer l'échelle.

L'échelle et la position sont enregistrées avec le projet. Elles servent à la comparaison et ne modifient pas les positions des tuiles.

### Recadrer l'image

Le recadrage est facultatif. Il délimite la partie de l'image à conserver pour l'export.

1. Dans **Image finale**, sélectionnez l'outil **Recadrer (C)** dans la barre à gauche.
2. Faites glisser la souris sur l'image pour dessiner un rectangle autour de la zone à conserver.
3. Cliquez sur **Valider le recadrage** pour appliquer la sélection.
4. Pour revenir à l'image complète, cliquez sur **Annuler le recadrage**.

Les réglages de l'onglet **Calques** (opacité, lignes de couture, corrections de luminosité…) restent utilisables sur l'image recadrée.

Vérifiez la zone retenue avant l'export : le recadrage appliqué est utilisé pour l'image exportée.

### Exporter l'image

1. Cliquez sur **Exporter l'image…** ou utilisez **Fichier > Exporter / rapport…** (`Ctrl+E`).
2. Choisissez un dossier de destination que vous pourrez retrouver. **N'enregistrez pas l'export dans le cache du projet** : ce dossier contient des données de travail qui peuvent être supprimées.
3. Donnez un nom au fichier et choisissez le format.
4. Cliquez sur **Exporter…** et attendez la fin de l'opération.

Formats proposés :

| Format | À choisir si… |
|---|---|
| **TIFF 16 bits** | Vous souhaitez conserver une grande profondeur d'image et travailler sur un fichier de qualité. C'est le choix conseillé si vous n'avez pas d'autre exigence. |
| **TIFF 8 bits** | Vous avez besoin d'un TIFF plus compatible avec certains logiciels et acceptez une précision moindre. |
| **JPEG, perte de précision** | Vous souhaitez un fichier plus facile à partager et acceptez une compression avec perte. |
| **PSD 16 bits (Photoshop)** | Vous souhaitez ouvrir le résultat dans Photoshop avec des calques correspondant aux tuiles et aux lignes de couture. |
| **PSB 16 bits (Photoshop, grand format)** | Vous travaillez avec une mosaïque très grande ; ce format est prévu pour les grands documents Photoshop. |

Pour un **TIFF 16 bits**, vous pouvez aussi régler la pyramide, le canal alpha du masque, l'aperçu JPEG et la compression. Ces options sont désactivées en **TIFF 8 bits**. Pour une première utilisation, les valeurs proposées conviennent généralement. Un rapport d'assemblage HTML est proposé par défaut : une page qui résume les points à vérifier, l'image exportée et les traitements appliqués ; si vous le gardez, choisissez aussi où enregistrer le rapport lorsque la fenêtre correspondante s'ouvre.

L'export se fait en pleine résolution. Selon la taille des images, le fichier peut être très volumineux et l'opération prendre du temps. Si un nom de fichier ou un format ne correspond pas, l'application vous le signalera.

## Enregistrer, rouvrir et annuler des actions

### Enregistrer

- Utilisez **Fichier > Enregistrer le projet** ou `Ctrl+S`.
- Le projet est un fichier `.projPolyptik`. Enregistrez-le dans un endroit distinct du cache et facile à retrouver.
- Au retour à l'accueil, **Ne pas enregistrer** laisse les modifications en mémoire tant que le projet reste ouvert. Elles ne sont pas écrites sur disque. Choisissez **Enregistrer** pour les conserver après fermeture ou **Annuler** pour rester dans le projet.

Le fichier du projet mémorise les réglages et l'organisation des tuiles, mais il dépend toujours des fichiers TIFF source à leur emplacement d'origine. Le fichier image exporté est un document séparé.

### Annuler et rétablir

Utilisez **Édition > Annuler** pour revenir sur la dernière action disponible, et **Édition > Rétablir** pour restaurer une action annulée. Les commandes sont grisées lorsqu'aucune action de ce type n'est disponible. Si vous n'êtes pas certain de l'effet d'une action, enregistrez d'abord le projet.

Annuler une action n'est pas la même chose qu'enregistrer : utilisez `Ctrl+S` pour conserver les modifications du projet.

### Revenir à l'accueil et projets récents

**Fichier > Retour à l'accueil** affiche les projets récents. Pour supprimer une entrée de projet récent, vérifiez bien la confirmation : la suppression retire le fichier de projet et son cache de calcul. Elle ne supprime pas les TIFF source ni les images déjà exportées.

## Comprendre le journal et le cache

### Journal

Le **Journal** conserve les informations de traitement, les avertissements et les erreurs. Ouvrez-le depuis le menu **Affichage > Panneaux** si vous ne le voyez pas. En cas de problème, lisez les messages les plus récents et communiquez-les au support informatique. Après confirmation, **Effacer** supprime toutes les entrées, y compris celles masquées par les filtres. Copiez les messages utiles avant de vider le journal.

### Cache

Le cache contient des aperçus, des données intermédiaires, des points de reprise et parfois l'image finale de travail. Il permet de reprendre certains calculs sans tout recommencer.

Le bouton **Libérer l'espace du cache** se trouve dans l'onglet **Grille**. Cette action efface les données de travail, les points de reprise et l'historique d'annulation. Relancez le calcul pour retrouver la mosaïque et pouvoir l'exporter. Il **ne supprime pas les TIFF source ni les images exportées**. N'utilisez cette commande que si vous avez besoin de récupérer de l'espace et que vous êtes prêt à recalculer.

## Résoudre les problèmes courants

| Problème | Que faire |
|---|---|
| Un mode est grisé ou inaccessible. | Il faut d'abord calculer l'étape précédente. Retournez dans **Tuiles** et lancez **Tout lancer**. |
| La grille ne se valide pas. | Vérifiez les valeurs **Lignes** et **Colonnes**, les fichiers TIFF et la présence d'une tuile dans chaque case. Corrigez les messages affichés avant de relancer. |
| Les tuiles ne sont pas dans le bon ordre. | Vérifiez les cases une par une. Des noms comme `_C00_R00`, `_C01_R00`, `_C00_R01` permettent de décrire les coordonnées ; après un changement du nombre de lignes ou de colonnes, contrôlez de nouveau la grille. |
| Le projet indique qu'une image est absente. | Le TIFF a probablement été déplacé, renommé ou supprimé. Replacez-le à son emplacement d'origine. |
| LightGlue n'est pas proposé. | Le modèle requis n'est pas disponible dans cette installation. Choisissez une autre méthode d'appariement ou demandez de l'aide à votre support. |
| Le bouton affiche **En attente…** après l'import. | L'application prépare les aperçus en arrière-plan. Attendez la fin de cette préparation. |
| Le calcul échoue ou une tuile ne peut pas être lue. | Vérifiez que le fichier source s'ouvre normalement et que le Journal indique la tuile concernée. La validation de la grille vérifie les informations du fichier ; une erreur de lecture peut malgré tout apparaître au moment du calcul. |
| L'export est indisponible. | Attendez la fin du calcul. Vérifiez aussi que l'image finale existe : si aucun calcul final n'a réussi, relancez l'assemblage. |
| L'export refuse le dossier choisi. | Choisissez un dossier ordinaire comme **Documents** ou un dossier de travail partagé, pas le dossier de cache du projet. |
| Il n'y a plus assez d'espace disque. | Vérifiez l'espace disponible avant de recommencer. Vous pouvez libérer le cache si vous acceptez de recalculer les résultats ; ne supprimez pas les photos source. |

Si le problème persiste, notez le nom du projet, l'étape en cours et le message exact du Journal, puis transmettez-les au support informatique.

## Liste de contrôle rapide

Avant le calcul :

- [ ] Le projet est nommé et enregistré (`Ctrl+S`).
- [ ] Les TIFF source sont dans un emplacement stable.
- [ ] Le nombre de lignes et de colonnes correspond à la prise de vue.
- [ ] Les tuiles sont dans les bonnes cases et aucune case requise n'est vide.
- [ ] Le recouvrement est réglé si vous connaissez les valeurs.
- [ ] Les méthodes choisies dans **Chaîne** conviennent au projet.

Avant de terminer :

- [ ] Les paires qui demandent une vérification ont été examinées.
- [ ] Les corrections manuelles ont été suivies d'un recalcul.
- [ ] Les lignes de couture et l'image finale ont été contrôlées.
- [ ] Le recadrage est correct ou a été annulé.
- [ ] L'image a été exportée dans un dossier qui n'est pas le cache.
- [ ] Le projet a été enregistré une dernière fois.
